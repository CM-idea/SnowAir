#pragma once
// 录制会话时钟：视频采集、WASAPI 音频、暂停恢复都映射到同一条 QPC 时间轴。
// 这里只做“时间换算”，不涉及采集/编码，便于单独测试和替换。
#include <windows.h>
#include <cstdint>
#include <mutex>
#include <vector>

class RecorderClock
{
public:
    void Start()
    {
        LARGE_INTEGER f{}, now{};
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&now);
        std::lock_guard<std::mutex> lock(mutex_);
        freq_ = f.QuadPart > 0 ? f.QuadPart : 1;
        anchorQpc_ = now.QuadPart;
        anchor100ns_ = QpcTo100ns(now.QuadPart);
        pausedTotal100ns_ = 0;
        pauseStart100ns_ = 0;
        pauses_.clear();
        started_ = true;
    }

    void Pause()
    {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_ || pauseStart100ns_ != 0)
            return;
        pauseStart100ns_ = QpcTo100ns(now.QuadPart);
    }

    void Resume()
    {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_ || pauseStart100ns_ == 0)
            return;
        const int64_t end = QpcTo100ns(now.QuadPart);
        const int64_t duration = end > pauseStart100ns_ ? end - pauseStart100ns_ : 0;
        pauses_.push_back({ pauseStart100ns_, end });
        pausedTotal100ns_ += duration;
        pauseStart100ns_ = 0;
    }

    bool IsPaused() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return pauseStart100ns_ != 0;
    }

    bool Started() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return started_;
    }

    int64_t NowQpc() const
    {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return now.QuadPart;
    }

    // QPC 刻度 → 会话 PTS（100ns，已扣掉暂停）。时间点落在暂停区间内或早于
    // Start() 时返回 -1；调用方据此丢弃这一帧/这一包。
    int64_t ToPts(const int64_t qpcTicks) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_ || qpcTicks <= 0)
            return -1;
        return MapLocked(QpcTo100ns(qpcTicks));
    }

    // WASAPI 的 pu64QPCPosition 已经是 100ns，不需要再按 QPC 频率换算。
    int64_t ToPts100ns(const int64_t qpc100ns) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_ || qpc100ns <= 0)
            return -1;
        return MapLocked(qpc100ns);
    }

    // 当前会话 PTS；暂停期间返回 -1，避免把暂停时长算进时间线。
    int64_t NowPts() const
    {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_ || pauseStart100ns_ != 0)
            return -1;
        return MapLocked(QpcTo100ns(now.QuadPart));
    }

private:
    struct PauseInterval
    {
        int64_t start100ns = 0;
        int64_t end100ns = 0;
    };

    int64_t QpcTo100ns(const int64_t ticks) const
    {
        // long double 避免 ticks * 10^7 在超长录制时溢出，同时精度远高于 100ns。
        return static_cast<int64_t>(
            static_cast<long double>(ticks) * 10000000.0L /
            static_cast<long double>(freq_ > 0 ? freq_ : 1));
    }

    int64_t MapLocked(const int64_t absolute100ns) const
    {
        if (absolute100ns < anchor100ns_)
            return -1;

        int64_t removed = 0;
        for (const auto& p : pauses_)
        {
            const int64_t end = p.end100ns > 0 ? p.end100ns : INT64_MAX;
            if (absolute100ns >= p.start100ns && absolute100ns < end)
                return -1;
            if (p.end100ns > 0 && absolute100ns >= p.end100ns)
                removed += p.end100ns - p.start100ns;
        }

        // 当前暂停尚未 Resume：所有“现在/之后”的时间点都视为暂停内。
        if (pauseStart100ns_ != 0 && absolute100ns >= pauseStart100ns_)
            return -1;

        return absolute100ns - anchor100ns_ - removed;
    }

    mutable std::mutex mutex_;
    int64_t freq_ = 1;
    int64_t anchorQpc_ = 0;
    int64_t anchor100ns_ = 0;
    int64_t pausedTotal100ns_ = 0;
    int64_t pauseStart100ns_ = 0;
    std::vector<PauseInterval> pauses_;
    bool started_ = false;
};
