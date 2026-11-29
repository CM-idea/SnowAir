#include "pch.h"
#include <wincrypt.h>
#include "FowStore.h"

// DPAPI 在 crypt32.dll；用 pragma 省得改四份 vcxproj 配置。
#pragma comment(lib, "crypt32.lib")

namespace
{
    constexpr BYTE kMagic[4]{ 'F', 'O', 'W', 'C' };
    constexpr WORD kVersion{ 1 };
    constexpr WORD kAlgDpapi{ 1 };
    constexpr DWORD kHeaderBytes{ 12 };
    // 异常文件不整份读进内存：正常历史 300 条也就几 MB。
    constexpr ULONGLONG kMaxFileBytes{ 256ull * 1024 * 1024 };

    std::string toUtf8(const std::wstring& s)
    {
        if (s.empty()) return {};
        const int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
        if (n <= 0) return {};
        std::string out((size_t)n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), out.data(), n, nullptr, nullptr);
        return out;
    }

    std::wstring fromUtf8(const std::string& s)
    {
        if (s.empty()) return {};
        const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
        if (n <= 0) return {};
        std::wstring out((size_t)n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), out.data(), n);
        return out;
    }

    // 本机标识：让数据额外绑定到这一台机器。
    // DPAPI 本身已经绑定用户账户；漫游配置下同一账户换机器仍能读取，
    // 把 MachineGuid 混进 entropy 之后「换台电脑打不开」才成立。
    std::wstring machineGuid()
    {
        wchar_t buf[128]{};
        DWORD cb = sizeof(buf);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Cryptography", L"MachineGuid",
                RRF_RT_REG_SZ, nullptr, buf, &cb) != ERROR_SUCCESS)
            return {};
        return buf;
    }

    std::string entropyBytes()
    {
        // 同一进程内固定一份：万一 HKLM 某次读取失败，也不会出现「写入用 A、读取用 B」。
        static const std::string cached = [] {
            std::string s{ "SnowAir/clipboard/v1" };
            const std::wstring guid = machineGuid();
            if (!guid.empty())
            {
                s += '|';
                s += toUtf8(guid);
            }
            return s;
        }();
        return cached;
    }

    bool protect(const std::vector<BYTE>& plain, std::vector<BYTE>& out, std::wstring& error)
    {
        const std::string ent = entropyBytes();
        DATA_BLOB in{ static_cast<DWORD>(plain.size()), const_cast<BYTE*>(plain.data()) };
        DATA_BLOB entropy{ static_cast<DWORD>(ent.size()), reinterpret_cast<BYTE*>(const_cast<char*>(ent.data())) };
        DATA_BLOB encrypted{};
        if (!CryptProtectData(&in, L"SnowAir clipboard", &entropy, nullptr, nullptr,
                CRYPTPROTECT_UI_FORBIDDEN, &encrypted))
        {
            error = wfmt(L"CryptProtectData failed (%lu)", GetLastError());
            return false;
        }
        out.assign(encrypted.pbData, encrypted.pbData + encrypted.cbData);
        LocalFree(encrypted.pbData);
        return true;
    }

    bool unprotect(const std::vector<BYTE>& encrypted, std::vector<BYTE>& out, std::wstring& error)
    {
        const std::string ent = entropyBytes();
        DATA_BLOB in{ static_cast<DWORD>(encrypted.size()), const_cast<BYTE*>(encrypted.data()) };
        DATA_BLOB entropy{ static_cast<DWORD>(ent.size()), reinterpret_cast<BYTE*>(const_cast<char*>(ent.data())) };
        DATA_BLOB plain{};
        if (!CryptUnprotectData(&in, nullptr, &entropy, nullptr, nullptr,
                CRYPTPROTECT_UI_FORBIDDEN, &plain))
        {
            error = wfmt(L"CryptUnprotectData failed (%lu)", GetLastError());
            return false;
        }
        out.assign(plain.pbData, plain.pbData + plain.cbData);
        LocalFree(plain.pbData);
        return true;
    }

    bool readWholeFile(const std::filesystem::path& file, std::vector<BYTE>& out, std::wstring& error)
    {
        HANDLE h = CreateFileW(file.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
        {
            error = wfmt(L"open failed (%lu)", GetLastError());
            return false;
        }
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(h, &size) || size.QuadPart <= 0
            || static_cast<ULONGLONG>(size.QuadPart) > kMaxFileBytes)
        {
            CloseHandle(h);
            error = L"bad file size";
            return false;
        }
        out.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        size_t done = 0;
        while (done < out.size())
        {
            const DWORD want = static_cast<DWORD>((std::min)(out.size() - done, (size_t)(1u << 20)));
            if (!ReadFile(h, out.data() + done, want, &read, nullptr) || read == 0)
            {
                CloseHandle(h);
                error = wfmt(L"read failed (%lu)", GetLastError());
                return false;
            }
            done += read;
        }
        CloseHandle(h);
        return true;
    }

    bool writeAtomic(const std::filesystem::path& file, const std::vector<BYTE>& bytes, std::wstring& error)
    {
        if (!file.parent_path().empty())
        {
            std::error_code ec;
            std::filesystem::create_directories(file.parent_path(), ec);
        }
        static std::atomic<unsigned long long> seq{ 0 };
        const std::wstring tmp = file.wstring() + L"." + std::to_wstring(GetCurrentProcessId())
            + L"." + std::to_wstring(++seq) + L".tmp";
        HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
        {
            error = wfmt(L"create temp failed (%lu)", GetLastError());
            return false;
        }
        bool ok = true;
        size_t done = 0;
        while (done < bytes.size())
        {
            const DWORD want = static_cast<DWORD>((std::min)(bytes.size() - done, (size_t)(1u << 20)));
            DWORD written = 0;
            if (!WriteFile(h, bytes.data() + done, want, &written, nullptr) || written != want)
            {
                ok = false;
                break;
            }
            done += written;
        }
        if (ok) ok = FlushFileBuffers(h) != FALSE;
        CloseHandle(h);
        if (!ok)
        {
            DeleteFileW(tmp.c_str());
            error = wfmt(L"write failed (%lu)", GetLastError());
            return false;
        }
        // 目标可能被杀软 / 同步盘 / 另一实例短暂占用：和 writeConfigAtomic 一样重试。
        for (int attempt = 0; attempt < 8; ++attempt)
        {
            if (MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
            const DWORD err = GetLastError();
            if (err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION && err != ERROR_LOCK_VIOLATION)
                break;
            Sleep(20);
        }
        error = wfmt(L"replace failed (%lu)", GetLastError());
        DeleteFileW(tmp.c_str());
        return false;
    }
}

namespace FowStore
{
    Status load(const std::filesystem::path& file, std::wstring& payload, std::wstring& error)
    {
        payload.clear();
        error.clear();
        std::error_code ec;
        if (!std::filesystem::exists(file, ec)) return Status::Missing;

        std::vector<BYTE> bytes;
        if (!readWholeFile(file, bytes, error)) return Status::Unreadable;
        if (bytes.size() <= kHeaderBytes) { error = L"truncated header"; return Status::Unreadable; }
        if (memcmp(bytes.data(), kMagic, sizeof(kMagic)) != 0) { error = L"bad magic"; return Status::Unreadable; }
        const WORD version = static_cast<WORD>(bytes[4] | (bytes[5] << 8));
        const WORD alg = static_cast<WORD>(bytes[6] | (bytes[7] << 8));
        if (version != kVersion) { error = wfmt(L"unsupported version %u", version); return Status::Unreadable; }
        if (alg != kAlgDpapi) { error = wfmt(L"unsupported alg %u", alg); return Status::Unreadable; }

        std::vector<BYTE> blob(bytes.begin() + kHeaderBytes, bytes.end());
        std::vector<BYTE> plain;
        if (!unprotect(blob, plain, error)) return Status::Unreadable;

        payload = fromUtf8(std::string(plain.begin(), plain.end()));
        if (payload.empty()) { error = L"empty payload"; return Status::Unreadable; }
        return Status::Ok;
    }

    bool save(const std::filesystem::path& file, const std::wstring& payload, std::wstring& error)
    {
        error.clear();
        if (payload.empty()) { error = L"refuse to write empty payload"; return false; }

        const std::string utf8 = toUtf8(payload);
        std::vector<BYTE> plain(utf8.begin(), utf8.end());
        std::vector<BYTE> blob;
        if (!protect(plain, blob, error)) return false;

        std::vector<BYTE> bytes;
        bytes.reserve(kHeaderBytes + blob.size());
        bytes.insert(bytes.end(), kMagic, kMagic + sizeof(kMagic));
        bytes.push_back(static_cast<BYTE>(kVersion & 0xFF));
        bytes.push_back(static_cast<BYTE>(kVersion >> 8));
        bytes.push_back(static_cast<BYTE>(kAlgDpapi & 0xFF));
        bytes.push_back(static_cast<BYTE>(kAlgDpapi >> 8));
        for (int i = 0; i < 4; ++i) bytes.push_back(0);   // reserved
        bytes.insert(bytes.end(), blob.begin(), blob.end());
        return writeAtomic(file, bytes, error);
    }

    bool selfCheck(std::wstring& error)
    {
        error.clear();
        const std::string sample = "snowair.fow.selftest";
        std::vector<BYTE> plain(sample.begin(), sample.end());
        std::vector<BYTE> blob, back;
        if (!protect(plain, blob, error)) return false;
        if (!unprotect(blob, back, error)) return false;
        if (std::string(back.begin(), back.end()) != sample)
        {
            error = L"roundtrip mismatch";
            return false;
        }
        return true;
    }
}
