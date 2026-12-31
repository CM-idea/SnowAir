#pragma once
// 录屏写盘线程：采集/混音只投递 sample，SinkWriter 的 WriteSample/Finalize
// 全部在这个线程里做。视频 sample 用固定数量的缓冲池，避免生产端复用正在写的缓冲。
#include <windows.h>
#include <objbase.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mfreadwrite.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>
#include "../compat/CComPtr.h"
#include "../RunLog.h"
#include "../TextFmt.h"

// 固定数量的视频帧缓冲。生产者 Acquire 一帧，writer 写完后 Release；
// 池空时生产者等待，形成有界背压。
class VideoFramePool
{
public:
    bool Init(const UINT32 bufferSize, const int count = 3)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        slots_.clear();
        stopped_ = false;
        for (int i = 0; i < count; ++i)
        {
            Slot slot;
            if (FAILED(MFCreateMemoryBuffer(bufferSize, &slot.buffer)))
                return false;
            if (FAILED(MFCreateSample(&slot.sample)))
                return false;
            if (FAILED(slot.sample->AddBuffer(slot.buffer)))
                return false;
            slots_.push_back(slot);
        }
        return true;
    }

    bool HasFree() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_) return false;
        for (const auto& slot : slots_)
            if (!slot.inUse) return true;
        return false;
    }

    int Acquire()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this]() {
            if (stopped_) return true;
            for (const auto& slot : slots_)
                if (!slot.inUse) return true;
            return false;
        });
        if (stopped_) return -1;
        for (size_t i = 0; i < slots_.size(); ++i)
        {
            if (!slots_[i].inUse)
            {
                slots_[i].inUse = true;
                return (int)i;
            }
        }
        return -1;
    }

    IMFMediaBuffer* Buffer(const int index) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return (index >= 0 && (size_t)index < slots_.size()) ? slots_[index].buffer : nullptr;
    }

    IMFSample* Sample(const int index) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return (index >= 0 && (size_t)index < slots_.size()) ? slots_[index].sample : nullptr;
    }

    void Release(const int index)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (index >= 0 && (size_t)index < slots_.size())
                slots_[index].inUse = false;
        }
        cv_.notify_one();
    }

    void Stop()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopped_ = true;
        }
        cv_.notify_all();
    }

private:
    struct Slot
    {
        CComPtr<IMFMediaBuffer> buffer;
        CComPtr<IMFSample> sample;
        bool inUse = false;
    };

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<Slot> slots_;
    bool stopped_ = false;
};

class MediaWriter
{
public:
    MediaWriter() = default;
    ~MediaWriter() { Abort(); }

    MediaWriter(const MediaWriter&) = delete;
    MediaWriter& operator=(const MediaWriter&) = delete;

    bool Start(IMFSinkWriter* sink, const DWORD videoStream, const DWORD audioStream,
        VideoFramePool* videoPool, const std::atomic<bool>* stopFlag = nullptr)
    {
        if (!sink) return false;
        // 采集线程和 writer 线程都在 MTA；MTA 内的接口指针可直接跨线程使用。
        std::lock_guard<std::mutex> lock(mutex_);
        if (started_ || thread_.joinable()) return false;
        sink_ = sink;
        videoStream_ = videoStream;
        audioStream_ = audioStream;
        videoPool_ = videoPool;
        stopFlag_ = stopFlag;
        closing_ = false;
        discardQueued_ = false;
        aborted_ = false;
        failed_ = false;
        finalHr_ = S_OK;
        queue_.clear();
        queuedBytes_ = 0;
        droppedVideo_ = 0;
        started_ = true;
        thread_ = std::thread([this]() { ThreadMain(); });
        return true;
    }

    bool WriteVideo(IMFSample* sample, const int slot, const size_t bytes)
    {
        return Enqueue(true, sample, slot, bytes);
    }

    bool WriteAudio(IMFSample* sample, const size_t bytes)
    {
        return Enqueue(false, sample, -1, bytes);
    }

    bool Failed() const
    {
        return failed_.load(std::memory_order_acquire);
    }

    // 正常收尾：关闭入队口、排空在途 sample 后 Finalize。
    // 只在后台收尾线程中调用，UI 线程不参与等待（见 CapVideo::stopAsync）。
    bool Finish()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!started_ && !thread_.joinable())
                return !failed_ && SUCCEEDED(finalHr_);
            closing_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable())
            thread_.join();
        RunLog::info(wfmt(L"record: writer finish dropped=%llu failed=%d hr=0x%08X",
            droppedVideo_, failed_.load() ? 1 : 0, (unsigned)finalHr_));
        return !failed_ && SUCCEEDED(finalHr_);
    }

    void Abort()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closing_ = true;
            discardQueued_ = true;
            aborted_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable())
            thread_.join();
    }

private:
    struct Packet
    {
        bool video = false;
        int slot = -1;
        CComPtr<IMFSample> sample;
        size_t bytes = 0;
    };

    bool Enqueue(const bool video, IMFSample* sample, const int slot, const size_t bytes)
    {
        if (!sample || bytes == 0 || bytes > kMaxBytes) return false;
        std::unique_lock<std::mutex> lock(mutex_);

        // 视频队列满时丢最旧的视频 sample，保最新画面；音频不参与丢帧。
        // 这样 writer 慢时采集端不会被旧 4K 帧拖住。
        auto dropOldestVideo = [&]() -> bool {
            for (auto it = queue_.begin(); it != queue_.end(); ++it)
            {
                if (!it->video)
                    continue;
                queuedBytes_ = it->bytes > queuedBytes_ ? 0 : queuedBytes_ - it->bytes;
                if (it->slot >= 0 && videoPool_)
                    videoPool_->Release(it->slot);
                queue_.erase(it);
                ++droppedVideo_;
                return true;
            }
            return false;
        };
        if (video)
        {
            while ((queue_.size() >= kMaxPackets || queuedBytes_ + bytes > kMaxBytes)
                && dropOldestVideo())
            {
            }
        }

        // 等队列腾位置时也盯着「录制已停止」标志：无论保存/完成还是取消，都不能被
        // 慢编码器拖住，否则采集线程卡在 Enqueue 里，MustEnd 根本没有机会在循环
        // 顶部被检查到，收尾线程又会一直等它 join（issue #314）。
        // 用带超时的等待而不是依赖别人 notify：停止标志是原子量，由 UI 线程写入。
        auto stopRequested = [this]() {
            return stopFlag_ && stopFlag_->load(std::memory_order_relaxed);
        };
        while (!closing_ && !failed_ && !stopRequested() &&
            (queue_.size() >= kMaxPackets || queuedBytes_ + bytes > kMaxBytes)) {
            cv_.wait_for(lock, std::chrono::milliseconds(50));
        }
        if (closing_ || failed_ || stopRequested()) return false;

        Packet packet;
        packet.video = video;
        packet.slot = slot;
        packet.sample = sample;
        packet.bytes = bytes;
        queuedBytes_ += bytes;
        queue_.push_back(packet);
        cv_.notify_one();
        return true;
    }

    void ThreadMain()
    {
        const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        CComPtr<IMFSinkWriter> sink = sink_;
        if (!sink)
        {
            failed_.store(true, std::memory_order_release);
            finalHr_ = E_FAIL;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (auto& packet : queue_)
                    if (packet.video && packet.slot >= 0 && videoPool_)
                        videoPool_->Release(packet.slot);
                queue_.clear();
            }
            cv_.notify_all();
            if (SUCCEEDED(comHr)) CoUninitialize();
            return;
        }
        ULONGLONG lastStatsMs = GetTickCount64();
        for (;;)
        {
            Packet packet;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this]() {
                    return closing_ || failed_ || discardQueued_ || !queue_.empty();
                });
                if (discardQueued_ || (queue_.empty() && (closing_ || failed_))) break;
                if (queue_.empty()) continue;
                packet = queue_.front();
                queue_.pop_front();
                queuedBytes_ = packet.bytes > queuedBytes_ ? 0 : queuedBytes_ - packet.bytes;
            }
            cv_.notify_all();

            if (packet.video)
            {
                if (packet.sample && sink)
                    finalHr_ = sink->WriteSample(videoStream_, packet.sample);
                if (videoPool_ && packet.slot >= 0)
                    videoPool_->Release(packet.slot);
            }
            else if (packet.sample && sink)
            {
                finalHr_ = sink->WriteSample(audioStream_, packet.sample);
            }

            if (FAILED(finalHr_))
            {
                failed_.store(true, std::memory_order_release);
                break;
            }

            // 每 5 秒一条落盘探针：慢编码时能直接看出是队列积压还是 WriteSample 本身慢
            const ULONGLONG now = GetTickCount64();
            if (now - lastStatsMs >= 5000)
            {
                lastStatsMs = now;
                size_t q = 0;
                uint64_t dropped = 0;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    q = queue_.size();
                    // droppedVideo_ 由采集线程在 Enqueue 的锁内递增；这里也必须在锁内读。
                    dropped = droppedVideo_;
                }
                RunLog::info(wfmt(L"record: writer stats queue=%llu dropped=%llu",
                    (unsigned long long)q, (unsigned long long)dropped));
            }
        }

        const ULONGLONG finalizeStart = GetTickCount64();
        // Abort 表示本次录制作废（例如未写入任何帧）。MP4 sink 缺少视频流首帧时，
        // Finalize 会无限期等待；此时必须跳过 Finalize，否则 stop() 中的 join 会阻塞 UI 线程。
        if (!failed_.load(std::memory_order_acquire) && !aborted_ && sink)
            finalHr_ = sink->Finalize();
        RunLog::info(wfmt(L"record: writer finalize %llums hr=0x%08X aborted=%d",
            GetTickCount64() - finalizeStart, (unsigned)finalHr_, aborted_ ? 1 : 0));

        if (videoPool_)
        {
            // 失败退出时把队列里没写出去的视频槽位还回池子，避免生产者永久等待。
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto& packet : queue_)
                if (packet.video && packet.slot >= 0) videoPool_->Release(packet.slot);
            queue_.clear();
        }
        cv_.notify_all();

        if (SUCCEEDED(comHr))
            CoUninitialize();
    }

    static constexpr size_t kMaxPackets = 64;
    static constexpr size_t kMaxBytes = 128ull * 1024 * 1024;

    std::mutex mutex_;
    std::condition_variable cv_;
    std::thread thread_;
    CComPtr<IMFSinkWriter> sink_;
    VideoFramePool* videoPool_ = nullptr;
    DWORD videoStream_ = 0;
    DWORD audioStream_ = 0;
    const std::atomic<bool>* stopFlag_ = nullptr;
    std::deque<Packet> queue_;
    size_t queuedBytes_ = 0;
    uint64_t droppedVideo_ = 0;
    bool closing_ = false;
    bool discardQueued_ = false;
    std::atomic<bool> aborted_{ false };
    bool started_ = false;
    std::atomic<bool> failed_{ false };
    HRESULT finalHr_ = S_OK;
};
