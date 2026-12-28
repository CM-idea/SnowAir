#include "pch.h"
#include <filesystem>
#include <cstdio>
#include <thread>
#include <shobjidl.h>
#include <wrl/client.h>
#include <winver.h>
#include "WinSettingPlugins.h"
#include "../App.h"
#include "../Plugin/PluginHost.h"
#include "../Net/HttpClient.h"
#include "SettingWidgets.h"
#include "SettingTheme.h"
#include "../Ocr/OcrModelManager.h"
#include "../Ocr/OcrRuntimeManager.h"
#include "../Ocr/OcrBadge.h"
#include "../Ocr/OcrPackVariant.h"
#include "../Ocr/LwPpOcrEngine.h"
#include "../Ocr/PluginPaths.h"
#include "../Translate/TranslateModelManager.h"
#include "../Translate/TranslatePackTable.h"
#include "../Translate/BergamotEngine.h"
#include "../Update.h"
#include "../Lang.h"
#include "../Setting.h"
#include "../RunLog.h"
#include "../Tool/IconCodes.h"

namespace {
	// 目录存在且非空
	bool dirNonEmpty(const std::filesystem::path& p)
	{
		std::error_code ec;
		if (!std::filesystem::is_directory(p, ec)) return false;
		auto it = std::filesystem::directory_iterator(p, ec);
		return !ec && it != std::filesystem::directory_iterator();
	}

	// 大小写无关、去掉末尾分隔符的目录键（C:\Foo\ 与 c:\foo 视为同一个目录）
	std::wstring pathKey(const std::filesystem::path& p)
	{
		std::error_code ec;
		auto canon = std::filesystem::weakly_canonical(p, ec);
		std::wstring key = (ec ? p : canon).native();
		for (auto& c : key) c = (wchar_t)towlower(c);
		while (key.size() > 3 && (key.back() == L'\\' || key.back() == L'/')) key.pop_back();
		return key;
	}

	// child 与 parent 相同，或 child 在 parent 之下
	bool sameOrInside(const std::wstring& child, const std::wstring& parent)
	{
		if (child.empty() || parent.empty()) return false;
		if (child == parent) return true;
		if (child.size() <= parent.size()) return false;
		if (child.compare(0, parent.size(), parent) != 0) return false;
		if (parent.back() == L'\\' || parent.back() == L'/') return true;   // 盘符根 / UNC 根
		const wchar_t next = child[parent.size()];
		return next == L'\\' || next == L'/';
	}

	bool sameName(const std::wstring& a, const wchar_t* b)
	{
		return _wcsicmp(a.c_str(), b) == 0;
	}

	// 用户选的是「放插件的父目录」，真正的插件根目录统一收在 <父目录>\SnowAir\plugin：
	// 只在自己新建的这一层里读写组件，父目录（哪怕就是桌面、文档）里用户自己的文件
	// 永远不会被当成插件组件搬走或删掉。默认位置 %AppData%\SnowAir\plugin 也是这个形状。
	std::filesystem::path pluginRootUnder(const std::filesystem::path& picked)
	{
		const std::wstring name = picked.filename().wstring();
		const std::wstring parentName = picked.parent_path().filename().wstring();
		// 已经指到 SnowAir\plugin 这一层：就用它自己
		if (sameName(name, L"plugin") && sameName(parentName, L"SnowAir")) return picked;
		// 指到 SnowAir 这一层：在它下面建 plugin，别出现 SnowAir\SnowAir\plugin
		if (sameName(name, L"SnowAir")) return picked / L"plugin";
		return picked / L"SnowAir" / L"plugin";
	}

	// 目录选择框的起始位置：当前根目录是 <父目录>\SnowAir\plugin 时回到那个父目录，
	// 老配置（根目录记在别处）就用根目录自己。
	std::filesystem::path pluginParentFor(const std::filesystem::path& root)
	{
		const std::wstring name = root.filename().wstring();
		const std::wstring parentName = root.parent_path().filename().wstring();
		if (sameName(name, L"plugin") && sameName(parentName, L"SnowAir")) {
			const auto up = root.parent_path().parent_path();
			if (!up.empty()) return up;
		}
		return root;
	}

	// 晾衣架插件包：固定资源名。release 必须上传 SnowAir-Rack.zip，
	// /releases/latest/download/ 会永远指向最新 release，不再依赖版本号检查。
	constexpr wchar_t kRackLatestUrl[] =
		L"https://github.com/CM-idea/SnowAir-Rack/releases/latest/download/SnowAir-Rack.zip";
	// 读已安装插件的真实文件版本。插件未能加载时 rackVersion() 为空，徽章不能拿一个
	// 过时的写死版本糊弄用户（那会让人以为刚装上来的是旧版）。
	std::wstring rackFileVersion(const std::filesystem::path& dll)
	{
		DWORD dummy = 0;
		const DWORD size = GetFileVersionInfoSizeW(dll.c_str(), &dummy);
		if (!size) return {};
		std::vector<BYTE> data(size);
		if (!GetFileVersionInfoW(dll.c_str(), 0, size, data.data())) return {};
		VS_FIXEDFILEINFO* ffi = nullptr;
		UINT bytes = 0;
		if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&ffi), &bytes)
			|| !ffi || bytes < sizeof(VS_FIXEDFILEINFO)) return {};
		return wfmt(L"%u.%u.%u",
			(unsigned)HIWORD(ffi->dwFileVersionMS), (unsigned)LOWORD(ffi->dwFileVersionMS),
			(unsigned)HIWORD(ffi->dwFileVersionLS));
	}

	// 启动隐藏进程跑一条命令（解压 zip 用；避免弹出 PowerShell 窗口）
	bool runHidden(const std::wstring& cmd, DWORD* exitCode = nullptr)
	{
		if (exitCode) *exitCode = 0;
		STARTUPINFOW si{ sizeof(si) };
		si.dwFlags = STARTF_USESHOWWINDOW;
		si.wShowWindow = SW_HIDE;
		PROCESS_INFORMATION pi{};
		std::vector<wchar_t> buf(cmd.begin(), cmd.end());
		buf.push_back(0);
		if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE,
			CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
			if (exitCode) *exitCode = GetLastError();
			return false;
		}
		WaitForSingleObject(pi.hProcess, INFINITE);
		DWORD code = 1;
		GetExitCodeProcess(pi.hProcess, &code);
		if (exitCode) *exitCode = code;
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		return code == 0;
	}

	std::wstring psQuote(const std::wstring& s)
	{
		std::wstring out = L"'";
		for (wchar_t c : s) {
			if (c == L'\'') out += L"''";
			else out += c;
		}
		out += L"'";
		return out;
	}

	// 把插件 zip 解到 stage 目录，校验 rack/rack.dll 确实存在
	bool extractRackPackage(const std::filesystem::path& zip, const std::filesystem::path& stage)
	{
		std::error_code ec;
		std::filesystem::remove_all(stage, ec);
		if (ec) {
			RunLog::warn(wfmt(L"rack update: clear stage failed (%lu) %s", ec.value(), stage.c_str()));
			return false;
		}
		ec.clear();
		std::filesystem::create_directories(stage, ec);
		if (ec) {
			RunLog::warn(wfmt(L"rack update: create stage failed (%lu) %s", ec.value(), stage.c_str()));
			return false;
		}
		std::wstring cmd = L"powershell -NoProfile -ExecutionPolicy Bypass -Command \"Expand-Archive -LiteralPath ";
		cmd += psQuote(zip.wstring());
		cmd += L" -DestinationPath ";
		cmd += psQuote(stage.wstring());
		cmd += L" -Force\"";
		DWORD exitCode = 0;
		if (!runHidden(cmd, &exitCode)) {
			RunLog::warn(wfmt(L"rack update: extract process failed (code=%lu) zip=%s stage=%s",
				exitCode, zip.c_str(), stage.c_str()));
			return false;
		}
		const auto dll = stage / L"rack" / L"rack.dll";
		const bool regular = std::filesystem::is_regular_file(dll, ec);
		if (!regular) {
			RunLog::warn(wfmt(L"rack update: extracted rack.dll missing (ec=%lu) %s",
				ec.value(), dll.c_str()));
			return false;
		}
		const auto size = std::filesystem::file_size(dll, ec);
		if (ec || size <= 100ull * 1024) {
			RunLog::warn(wfmt(L"rack update: extracted rack.dll invalid (ec=%lu size=%llu) %s",
				ec.value(), static_cast<unsigned long long>(ec ? 0 : size), dll.c_str()));
			return false;
		}
		return true;
	}

	// 上一次更新换下来的旧文件：进程退出、占用解除后，下次更新顺手清掉。
	void cleanupRackBackups(const std::filesystem::path& root)
	{
		std::error_code ec;
		for (auto it = std::filesystem::directory_iterator(root, ec);
			!ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
			if (!it->is_directory(ec)) continue;
			const std::wstring name = it->path().filename().wstring();
			if (name.rfind(L"_rack_backup_", 0) != 0) continue;
			std::error_code rm;
			std::filesystem::remove_all(it->path(), rm);
			if (!rm) RunLog::info(wfmt(L"rack update: removed stale backup %s", it->path().c_str()));
		}
	}

	// 把 stage/rack 安装到插件目录；保留旧的 data（用户晾衣架内容）不动。
	// 不能直接 copy_file(overwrite_existing)：DirectWrite 会映射 iconfont.ttf，插件卸载后
	// 这个映射仍可能留在进程里，覆盖写会稳定报 ERROR_USER_MAPPED_FILE(1224)。
	// 这里先把旧文件改名移到同一父目录的备份区（映射中的文件允许改名），再写新文件；
	// 任何一步失败都把已经动过的文件完整回滚，避免半新半旧。成功后的备份稍后清理，
	// 仍被旧映射占用的留到下次更新清理。
	bool copyRackTree(const std::filesystem::path& from, const std::filesystem::path& to)
	{
		struct BackupEntry {
			std::filesystem::path target;
			std::filesystem::path backup;
			bool hadOld = false;
		};
		std::error_code ec;
		std::filesystem::create_directories(to, ec);
		if (ec) {
			RunLog::warn(wfmt(L"rack update: create destination failed (%lu) %s", ec.value(), to.c_str()));
			return false;
		}
		const auto backupRoot = to.parent_path() /
			(L"_rack_backup_" + std::to_wstring(GetTickCount64()));
		std::filesystem::create_directories(backupRoot, ec);
		if (ec) {
			RunLog::warn(wfmt(L"rack update: create backup dir failed (%lu) %s",
				ec.value(), backupRoot.c_str()));
			return false;
		}
		std::vector<BackupEntry> entries;
		auto rollback = [&]() {
			for (auto rit = entries.rbegin(); rit != entries.rend(); ++rit) {
				std::error_code re;
				std::filesystem::remove(rit->target, re);
				if (re) {
					RunLog::warn(wfmt(L"rack update: rollback remove failed (%lu) %s",
						re.value(), rit->target.c_str()));
				}
				if (rit->hadOld) {
					std::filesystem::create_directories(rit->target.parent_path(), re);
					std::filesystem::rename(rit->backup, rit->target, re);
					if (re) {
						RunLog::warn(wfmt(L"rack update: rollback restore failed (%lu) %s",
							re.value(), rit->target.c_str()));
					}
				}
			}
		};
		bool failed = false;
		for (auto it = std::filesystem::recursive_directory_iterator(from, ec);
			!ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
			const auto rel = std::filesystem::relative(it->path(), from, ec);
			if (ec) break;
			// 用户数据（rack_items.json 等）只属于本地，绝不能被安装包覆盖
			const std::wstring relStr = rel.wstring();
			if (relStr == L"data" || relStr.rfind(L"data\\", 0) == 0) continue;
			const auto target = to / rel;
			if (it->is_directory(ec)) {
				std::filesystem::create_directories(target, ec);
				if (ec) {
					RunLog::warn(wfmt(L"rack update: create target dir failed (%lu) %s",
						ec.value(), target.c_str()));
					break;
				}
				continue;
			}
			if (!it->is_regular_file(ec)) {
				if (ec) break;
				continue;
			}
			std::filesystem::create_directories(target.parent_path(), ec);
			if (ec) {
				RunLog::warn(wfmt(L"rack update: create target parent failed (%lu) %s",
					ec.value(), target.c_str()));
				break;
			}
			const auto backup = backupRoot / rel;
			entries.push_back({ target, backup, false });
			auto& entry = entries.back();
			const bool exists = std::filesystem::exists(target, ec);
			if (ec) {
				RunLog::warn(wfmt(L"rack update: probe target failed (%lu) %s",
					ec.value(), target.c_str()));
				break;
			}
			if (exists) {
				if (!std::filesystem::is_regular_file(target, ec) || ec) {
					RunLog::warn(wfmt(L"rack update: target is not a regular file %s", target.c_str()));
					if (!ec) ec = std::make_error_code(std::errc::file_exists);
					break;
				}
				std::filesystem::create_directories(backup.parent_path(), ec);
				if (ec) {
					RunLog::warn(wfmt(L"rack update: create backup parent failed (%lu) %s",
						ec.value(), backup.c_str()));
					break;
				}
				// 映射中的文件不能覆盖，但可以改名移走；旧句柄继续指向备份文件。
				std::filesystem::rename(target, backup, ec);
				if (ec) {
					RunLog::warn(wfmt(L"rack update: move old aside failed (%lu) %s",
						ec.value(), target.c_str()));
					break;
				}
				entry.hadOld = true;
			}
			std::filesystem::copy_file(it->path(), target, std::filesystem::copy_options::none, ec);
			if (ec) {
				RunLog::warn(wfmt(L"rack update: write new file failed (%lu) src=%s dst=%s",
					ec.value(), it->path().c_str(), target.c_str()));
				break;
			}
		}
		if (ec) {
			RunLog::warn(wfmt(L"rack update: tree install ended with error (%lu) from=%s",
				ec.value(), from.c_str()));
			failed = true;
		}
		if (failed) {
			rollback();
			std::error_code rm;
			std::filesystem::remove_all(backupRoot, rm);
			if (rm) {
				RunLog::warn(wfmt(L"rack update: rollback backup cleanup failed (%lu) %s",
					rm.value(), backupRoot.c_str()));
			}
			return false;
		}
		std::error_code rm;
		std::filesystem::remove_all(backupRoot, rm);
		if (rm) {
			// 旧字体/旧 DLL 的映射要等进程退出才释放，留给下次更新清理。
			RunLog::info(wfmt(L"rack update: old files kept until next update (%lu) %s",
				rm.value(), backupRoot.c_str()));
		}
		return true;
	}

	// 语言文案里的 %1 替换
	std::wstring fillArg(std::wstring t, const std::wstring& arg)
	{
		if (auto pos = t.find(L"%1"); pos != std::wstring::npos) t.replace(pos, 2, arg);
		return t;
	}

	// 选择文件夹（IFileOpenDialog + FOS_PICKFOLDERS）；取消返回空
	std::wstring pickFolder(HWND owner, const std::wstring& initial)
	{
		using Microsoft::WRL::ComPtr;
		ComPtr<IFileOpenDialog> dlg;
		if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
			IID_PPV_ARGS(dlg.GetAddressOf()))) || !dlg)
			return {};
		DWORD opts{};
		dlg->GetOptions(&opts);
		dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
		const auto title = Lang::get(L"setting.pluginsCustomDir");
		dlg->SetTitle(title.c_str());
		if (!initial.empty()) {
			ComPtr<IShellItem> folder;
			if (SUCCEEDED(SHCreateItemFromParsingName(initial.c_str(), nullptr,
				IID_PPV_ARGS(folder.GetAddressOf()))) && folder)
				dlg->SetFolder(folder.Get());
		}
		if (FAILED(dlg->Show(owner))) return {};   // 用户取消
		ComPtr<IShellItem> item;
		if (FAILED(dlg->GetResult(item.GetAddressOf())) || !item) return {};
		PWSTR raw{ nullptr };
		if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw)) || !raw) return {};
		std::wstring out{ raw };
		CoTaskMemFree(raw);
		return out;
	}

	// 把旧插件目录里的组件复制到新目录（合并；同名文件以当前已下载的为准）。
	// 返回空 = 成功；否则返回出错的条目名。onProgress 按「已复制字节 / 总字节」回调，
	// 只在百分比变化时调，免得几千个小文件把 UI 线程刷爆。
	std::wstring copyPluginComponents(const std::filesystem::path& from, const std::filesystem::path& to,
		const std::function<void(unsigned, uint64_t, uint64_t)>& onProgress)
	{
		std::error_code ec;
		if (!std::filesystem::is_directory(from, ec)) return {};   // 还没装过组件

		// 先量一遍总量（字节数），才有百分比可报
		uint64_t total = 0;
		for (auto it = std::filesystem::recursive_directory_iterator(from, ec);
			!ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
			std::error_code fec;
			if (it->is_regular_file(fec)) total += it->file_size(fec);
		}
		if (ec) return from.wstring();

		std::filesystem::create_directories(to, ec);
		if (ec) return to.wstring();

		uint64_t done = 0;
		unsigned lastPct = 101;
		for (auto it = std::filesystem::recursive_directory_iterator(from, ec);
			!ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
			const auto rel = std::filesystem::relative(it->path(), from, ec);
			if (ec) break;
			const auto target = to / rel;

			std::error_code kec;
			if (it->is_directory(kec)) {
				std::filesystem::create_directories(target, ec);
				if (ec) return rel.wstring();
				continue;
			}
			if (!it->is_regular_file(kec)) continue;   // 跳过链接等其它类型

			std::error_code cec;
			std::filesystem::create_directories(target.parent_path(), cec);
			if (!cec) std::filesystem::copy_file(it->path(), target,
				std::filesystem::copy_options::overwrite_existing, cec);
			if (cec) return rel.wstring();

			done += it->file_size(kec);
			const unsigned pct = total ? (unsigned)(done * 100 / total) : 100;
			if (pct != lastPct) {
				lastPct = pct;
				if (onProgress) onProgress(pct, done, total);
			}
		}
		if (ec) return from.wstring();
		return {};
	}

	// 清掉旧目录（尽力而为）：正在被占用的 DLL 删不掉就留着，不影响新目录
	void removePluginComponents(const std::filesystem::path& dir)
	{
		std::error_code ec;
		std::filesystem::directory_iterator it(dir, ec);
		if (ec) return;
		// 先收集再删：边遍历边删目录在部分实现上会让迭代器失效
		std::vector<std::filesystem::path> entries;
		for (const auto& entry : it) entries.push_back(entry.path());
		for (const auto& p : entries) std::filesystem::remove_all(p, ec);
		std::filesystem::remove(dir, ec);   // 空了才删得掉
	}
	// 离线文字识别只提供 PP-OCRv6（v5/v4 的 RapidOCR.dll 方案已下架，见 OcrPackVariant.h），
	// 档位（轻量/标准）由卡片标题行的下拉选择。
	constexpr int kOcrVariantMax = 1;

	// 「正在下载」省略号动画的定时器（本页独用；WM_APP + id 交给 onTimer）。
	// 取 0x3C00：低于 TextBox 的 timerId 基数 0x4200，绝不与其自增 id 撞车。
	constexpr UINT kDotsTimerId{ 0x3C00 };
	constexpr UINT kDotsIntervalMs{ 420 };

	// 语言包清单 / 顺序 / 文案键 / 体积提示统一在 TranslatePackTable.h 的
	// kTranslatePacks 里；下载清单（TranslateModelManager）和本页下拉读同一张表。

	// 标题行内嵌下拉的宽度（= 离线文字识别「模型档位」下拉的宽度）。
	// 离线翻译的语言包下拉要在这个宽度上再加「两个标题的文字宽度差」，右缘才和上一个卡片对齐
	// （见 build：中文「离线文字识别」比「离线翻译」宽两个汉字，英文差得更多，必须实测）。
	constexpr float kTitleDdlW = 120.f;
	// 语言包下拉一屏露几行（其余滚轮查看）。搜索模式下没有「当前选中项」首行复刻，
	// 这里的 6 行就是用户实际看到的 6 个选项。
	constexpr int kLangPackVisibleRows = 6;
}

WinSettingPlugins::WinSettingPlugins(Ling::WinBase* parent) : Ling::Node(parent)
{
	setFlexDirection(Ling::FlexDirection::Column);
	build();
	// 下载按钮非常驻：跟随窗口鼠标移动判断光标是否落在某张卡片上
	auto weakThis = getWeakThis();
	hoverTok = win->onMouseMove.add([this, weakThis](POINT pos) {
		if (!weakThis.lock()) return;
		this->updateHover(pos);
		});
	// 「正在下载」省略号动画
	timerTok = win->onTimer.add([this, weakThis](UINT id) {
		if (id != kDotsTimerId) return;
		if (!weakThis.lock()) return;
		this->dotsPhase = (this->dotsPhase + 1) % 4;
		this->applyDots();
		});
	// 后台/关于页查到晾衣架新版本时，插件卡片要立刻从红色删除钮换成绿色更新钮
	rackUpdateTok = Update::onRackUpdateChanged().add([this, weakThis]() {
		if (!weakThis.lock()) return;
		this->refreshStatus();
		POINT pt{}; GetCursorPos(&pt); ScreenToClient(win->hwnd, &pt);
		this->updateHover(pt);
		});
	// 每日检查的记账跨进程保存，但查询结果只在内存里：同一天重启后再打开本页，
	// 没有这次按需刷新就会一直拿不到晾衣架最新版本、更新按钮也不出现。
	if (Update::rackLatestVersion().empty()) Update::checkRackUpdate(true);
}

WinSettingPlugins::~WinSettingPlugins()
{
	stopDots();
	win->onMouseMove.remove(hoverTok);
	win->onTimer.remove(timerTok);
	Update::onRackUpdateChanged().remove(rackUpdateTok);
}

// 生成一张插件卡片：卡片容器 + 顶部行（左说明列 / 右方形图标按钮）+ 徽章行
WinSettingPlugins::PackUi WinSettingPlugins::makePack(Ling::Node* parent,
	const std::wstring& title, const std::wstring& desc)
{
	PackUi ui;
	ui.card = parent->makeChild<Ling::Node>();
	ui.card->setFlexDirection(Ling::FlexDirection::Column);
	ui.card->setWidthPercent(100.f);
	ui.card->setBg(0);   // 卡片不用背景色
	ui.card->setBorder(1.f, SettingTheme::border);
	ui.card->setBorderRadius(SettingTheme::radiusLg);
	ui.card->setPadding(SettingTheme::sp3, SettingTheme::sp3, SettingTheme::sp3, SettingTheme::sp3);
	ui.card->setMarginBottom(SettingTheme::blockGap);

	auto* top = ui.card->makeChild<Ling::Node>();
	top->setFlexDirection(Ling::FlexDirection::Row);
	top->setWidthPercent(100.f);
	top->setAlignItems(Ling::Align::FlexStart);

	// 左列：标题行（标题 + 内嵌下拉）/ 说明 / 进度
	auto* col = top->makeChild<Ling::Node>();
	col->setFlexDirection(Ling::FlexDirection::Column);
	col->setWidthPercent(0.f);
	col->setFlexGrow(1.f);
	col->setFlexShrink(1.f);
	col->setMarginRight(SettingTheme::sp3);

	ui.titleRow = col->makeChild<Ling::Node>();
	ui.titleRow->setFlexDirection(Ling::FlexDirection::Row);
	ui.titleRow->setWidthPercent(100.f);
	ui.titleRow->setAlignItems(Ling::Align::Center);

	auto* t = ui.titleRow->makeChild<Ling::Label>();
	t->setText(title);
	t->setFontSize(SettingTheme::fontBase);
	t->setColor(SettingTheme::textPrimary);
	t->setFlexShrink(0.f);

	ui.desc = col->makeChild<Ling::Label>();
	ui.desc->setText(desc);
	ui.desc->setFontSize(SettingTheme::fontSm);
	ui.desc->setColor(SettingTheme::textSecondary);
	ui.desc->setWidthPercent(100.f);
	ui.desc->setMarginTop(4.f);
	ui.desc->setJustifyContent(Ling::Justify::Start);
	ui.desc->setAlignItems(Ling::Align::FlexStart);

	ui.progress = col->makeChild<Ling::Label>();
	ui.progress->setFontSize(SettingTheme::fontSm);
	ui.progress->setColor(SettingTheme::textTertiary);
	ui.progress->setWidthPercent(100.f);
	ui.progress->setMarginTop(4.f);
	ui.progress->setJustifyContent(Ling::Justify::Start);
	ui.progress->setAlignItems(Ling::Align::FlexStart);
	ui.progress->hide();

	// 徽章行（默认隐藏）：只占左侧介绍列宽度，多个徽章放不下时自动换行。
	ui.badgeRow = col->makeChild<Ling::Node>();
	ui.badgeRow->setFlexDirection(Ling::FlexDirection::Row);
	ui.badgeRow->setFlexWrap(Ling::Wrap::Wrap);
	ui.badgeRow->setWidthPercent(100.f);
	ui.badgeRow->setAlignItems(Ling::Align::FlexStart);
	ui.badgeRow->setMarginTop(10.f);
	ui.badgeRow->hide();

	// 右列：右上角方形图标按钮（36×36）
	auto* actions = top->makeChild<Ling::Node>();
	actions->setFlexDirection(Ling::FlexDirection::Column);
	actions->setWidth(36.f);
	actions->setHeight(36.f);     // 固定占位：按钮显隐不再改卡片高度（否则鼠标进出卡片时下方整体跳动）
	actions->setFlexShrink(0.f);
	actions->setAlignItems(Ling::Align::FlexEnd);

	ui.dlBtn = actions->makeChild<Ling::Button>();
	ui.dlBtn->setText(Icon::Download);
	ui.dlBtn->setFontFamily(Icon::Family);
	ui.dlBtn->setFontSize(18.f);
	ui.dlBtn->setSize(36.f, 36.f);
	ui.dlBtn->setPadding(0.f, 0.f, 0.f, 0.f);
	ui.dlBtn->setBorderRadius(SettingTheme::radiusLg);
	ui.dlBtn->setBorder(0.f, 0);
	// 配色随主题：neutral secondary 底 + foreground 图标；悬停色取同值
	ui.dlBtn->setBg(SettingTheme::secondary);
	ui.dlBtn->setHoverBg(SettingTheme::secondary);
	ui.dlBtn->setColor(SettingTheme::foreground);
	ui.dlBtn->setHoverColor(SettingTheme::foreground);
	ui.dlBtn->setFlexDirection(Ling::FlexDirection::Row);
	ui.dlBtn->setJustifyContent(Ling::Justify::Center);
	ui.dlBtn->setAlignItems(Ling::Align::Center);
	ui.dlBtn->setVisible(false);                       // 非常驻：鼠标停在卡片上才显示

	// 删除按钮（同款方形图标，默认隐藏）：已安装 + 鼠标停在卡片上时显示，
	// 出现在下载按钮同一位置（下载按钮此时已隐藏）
	ui.delBtn = actions->makeChild<Ling::Button>();
	ui.delBtn->setText(Icon::Remove);
	ui.delBtn->setFontFamily(Icon::Family);
	ui.delBtn->setFontSize(18.f);
	ui.delBtn->setSize(36.f, 36.f);
	ui.delBtn->setPadding(0.f, 0.f, 0.f, 0.f);
	ui.delBtn->setBorderRadius(SettingTheme::radiusLg);
	ui.delBtn->setBorder(0.f, 0);
	// 删除按钮：destructive 20% 底 + destructive 图标，与其它按钮一致不做停悬变化
	const uint32_t delTint = (SettingTheme::destructive & 0xFFFFFF00u) | 0x33u;
	ui.delBtn->setBg(delTint);
	ui.delBtn->setHoverBg(delTint);
	ui.delBtn->setColor(SettingTheme::destructive);
	ui.delBtn->setHoverColor(SettingTheme::destructive);
	ui.delBtn->setFlexDirection(Ling::FlexDirection::Row);
	ui.delBtn->setJustifyContent(Ling::Justify::Center);
	ui.delBtn->setAlignItems(Ling::Align::Center);
	ui.delBtn->setVisible(false);

	// 下载 / 删除（含更新）共用右上角同一个 36×36 槽位：两个都绝对定位叠在一起。
	// ⚠ 不能只靠 setVisible 切换：setVisible 只改视觉可见性、不写 display:none，
	//   被隐藏的那个仍然参与 Yoga 排版，删除按钮会被排到下载按钮下方 36px，
	//   表现为"已安装卡片的按钮没贴右上角、只有下载按钮的卡片却正常"。
	ui.dlBtn->setPositionType(Ling::Position::Absolute);
	ui.dlBtn->setPosition(Ling::Edge::Left, 0.f);
	ui.dlBtn->setPosition(Ling::Edge::Top, 0.f);
	ui.delBtn->setPositionType(Ling::Position::Absolute);
	ui.delBtn->setPosition(Ling::Edge::Left, 0.f);
	ui.delBtn->setPosition(Ling::Edge::Top, 0.f);

	return ui;
}

// 用一组标签重填徽章行（先清空）；空列表 = 隐藏
void WinSettingPlugins::setBadges(Ling::Node* row, const std::vector<std::wstring>& labels)
{
	if (!row) return;
	row->removeAllChildren();
	if (labels.empty()) { row->hide(); return; }
	for (size_t i = 0; i < labels.size(); i++) {
		auto* badge = row->makeChild<Ling::Label>();
		badge->setText(labels[i]);
		badge->setFontSize(SettingTheme::fontXs);
		badge->setColor(SettingTheme::success);
		badge->setBg((SettingTheme::accentGreen & 0xFFFFFF00u) | 0x2Au);   // 官方绿 16%
		badge->setBorderRadius(SettingTheme::radiusSm);
		badge->setPadding(7.f, 2.f, 7.f, 2.f);
		badge->setFlexShrink(0.f);
		if (i + 1 < labels.size()) badge->setMarginRight(6.f);
	}
	row->show();
}

void WinSettingPlugins::refreshStatus()
{
	// —— 离线文字识别：徽章列出**所有已安装档位**（与下拉当前选择无关）——
	// 交互定义同离线翻译：切换到尚未下载的档位时，已安装的另一档位提示不能消失。
	const OcrPackVariant ocrVariant = OcrPack::clampVariant(ocrVariantIdx);
	auto& runtimeManager = OcrRuntimeManager::instance();
	const bool runtimeInstalled = runtimeManager.isInstalled(ocrVariant);
	const bool runtimeOutdated = runtimeManager.hasOutdated(ocrVariant);
	std::vector<std::wstring> ocrTiers;
	for (const OcrPackVariant v : { OcrPackVariant::Small, OcrPackVariant::Tiny }) {
		auto& modelManager = OcrModelManager::instance();
		const bool modelInstalled = modelManager.isInstalled(v);
		// 已装但发布号落后时 isInstalled 为 false；徽章不能因此消失，仍要显示"已安装"
		const bool modelOutdated = modelManager.hasOutdated(v);
		// 运行时是两档共用的；只有缺运行时的档位不算已安装档位，不因运行时落后误标另一档。
		if (OcrBadge::visible(modelInstalled, modelOutdated, runtimeInstalled, runtimeOutdated)) {
			// 档位勋章保留模型代际，不能只写“标准/轻量”；英文档位名用上游的 Tiny/Small。
			std::wstring tier = L"PP-OCRv6 " + Lang::get(v == OcrPackVariant::Small
				? L"setting.plugOcrSmall" : L"setting.plugOcrTiny");
			ocrTiers.push_back(OcrBadge::tier(tier, Lang::get(L"setting.plugOcrUpdatePrefix"), modelOutdated));
		}
	}
	std::vector<std::wstring> ocrBadges;
	if (!ocrTiers.empty()) {
		// 运行时是两档共用的，只显示一次；版本取实际安装记录，旧版更新前也如实显示。
		// 更新提示展示可升级到的目标版本；状态词放最前，先表明状态，再表明组件和版本。
		ocrBadges.push_back(OcrBadge::runtime(
			Lang::get(L"setting.plugOcrRuntime"), Lang::get(L"setting.plugOcrUpdatePrefix"),
			runtimeManager.availableVersion(), runtimeManager.installedVersion(), runtimeOutdated));
		ocrBadges.insert(ocrBadges.end(), ocrTiers.begin(), ocrTiers.end());
	}
	setBadges(ocrBadgeRow, ocrBadges);
	const bool ocrOk = OcrModelManager::instance().isInstalled(ocrVariant)
		&& OcrRuntimeManager::instance().isInstalled(ocrVariant);

	// —— 离线翻译：徽章列出**所有已安装语言包**（与下拉当前选择无关）——
	// 交互定义：切换到其他（未安装）语言时，已安装语言包的提示不能消失。
	auto& trMgr = TranslateModelManager::instance();
	const std::wstring trPackId = kTranslatePacks[trPackIdx].id;
	const bool trDllOk = trMgr.isDllInstalled();
	const bool trLidOk = trMgr.isLidModelInstalled();
	const bool trPackOk = trDllOk && trMgr.isPackInstalled(trPackId);
	// 旧版语言包缺少共享语种识别模型：视为可更新，而不是要求用户删除重下整个语言包。
	const bool trUpdate = trPackOk && !trLidOk;
	const bool trOk = trPackOk && trLidOk;
	std::vector<std::wstring> trBadges;
	for (const auto& id : trMgr.installedPacks()) {
		std::wstring label = id;
		for (int i = 0; i < kTranslatePackCount; i++)
			if (id == kTranslatePacks[i].id) { label = Lang::get(kTranslatePacks[i].labelKey); break; }
		if (id == trPackId && trUpdate) label = Lang::get(L"setting.plugOcrUpdatePrefix") + label;
		trBadges.push_back(label);
	}
	setBadges(trBadgeRow, trBadges);
	// 当前下拉选中项是否已装（决定显示下载还是删除）

	// —— 悬停状态（下载/删除按钮本身由 updateHover 控制显隐）——
	if (cards.size() >= 3) {
		const bool rackOk = PluginHost::instance().rackInstalled() ||
		                    PluginHost::instance().loaded();
		std::wstring rackVer = PluginHost::instance().rackVersion();
		if (rackVer.empty() && rackOk)
			rackVer = rackFileVersion(PluginPaths::root() / L"rack" / L"rack.dll");
		setBadges(rackBadgeRow, rackOk
			? std::vector<std::wstring>{ rackVer.empty() ? L"晾衣架" : L"晾衣架 v" + rackVer }
			: std::vector<std::wstring>{});
		// 有插件新版本：已安装卡片的删除按钮改成绿色刷新图标，点击直接更新
		const bool rackUpdate = rackOk && Update::rackUpdateAvailable();
		cards[CardRack].update = rackUpdate;
		if (auto* del = cards[CardRack].delBtn) {
			del->setFontFamily(Icon::Family);
			del->setFontSize(18.f);
			if (rackUpdate) {
				del->setText(Icon::Refresh);
				del->setBg(0x34C75933);        // 绿色 20% 底
				del->setHoverBg(0x34C75933);
				del->setColor(0x34C759FF);
				del->setHoverColor(0x34C759FF);
			}
			else {
				del->setText(Icon::Remove);
				del->setBg(0xFF383C33);        // 红色 20% 底
				del->setHoverBg(0xFF383C33);
				del->setColor(0xFF383CFF);
				del->setHoverColor(0xFF383CFF);
			}
		}
		cards[CardOcr].installed = ocrOk;
		cards[CardTr].installed = trOk || trUpdate;
		cards[CardRack].installed = rackOk;
		cards[CardRack].offer = !rackOk && !cards[CardRack].busy;
		// 离线识别：已装但发布号落后 → 删除钮位置改成绿色刷新钮，点击直接更新
		const bool ocrUpdate = OcrRuntimeManager::instance().hasOutdated(ocrVariant)
			|| OcrModelManager::instance().hasOutdated(ocrVariant);
		cards[CardOcr].update = ocrUpdate;
		cards[CardOcr].installed = ocrOk || ocrUpdate;
		if (auto* del = cards[CardOcr].delBtn) {
			del->setFontFamily(Icon::Family);
			del->setFontSize(18.f);
			if (ocrUpdate) {
				del->setText(Icon::Refresh);
				del->setBg(0x34C75933);
				del->setHoverBg(0x34C75933);
				del->setColor(0x34C759FF);
				del->setHoverColor(0x34C759FF);
			}
			else {
				del->setText(Icon::Remove);
				del->setBg(0xFF383C33);
				del->setHoverBg(0xFF383C33);
				del->setColor(0xFF383CFF);
				del->setHoverColor(0xFF383CFF);
			}
		}
		cards[CardOcr].offer = !ocrOk && !ocrUpdate && !cards[CardOcr].busy;
		cards[CardTr].update = trUpdate;
		if (auto* del = cards[CardTr].delBtn) {
			del->setFontFamily(Icon::Family);
			del->setFontSize(18.f);
			if (trUpdate) {
				del->setText(Icon::Refresh);
				del->setBg(0x34C75933);
				del->setHoverBg(0x34C75933);
				del->setColor(0x34C759FF);
				del->setHoverColor(0x34C759FF);
			}
			else {
				del->setText(Icon::Remove);
				del->setBg(0xFF383C33);
				del->setHoverBg(0xFF383C33);
				del->setColor(0xFF383CFF);
				del->setHoverColor(0xFF383CFF);
			}
		}
		cards[CardTr].offer = !trOk && !trUpdate && !cards[CardTr].busy;
		for (auto& c : cards) {
			// 下载中按钮常驻显示进度，不在这里隐藏
			if (!c.offer && c.dlBtn && !c.busy) c.dlBtn->setVisible(false);
			// 未安装就没有删除项可显示
			if (!c.installed && c.delBtn) c.delBtn->setVisible(false);
		}
	}

	// —— 统计（按插件目录计数组件，不计内部版本/份数）——
	int n = 0;
	if (dirNonEmpty(PluginPaths::ocrModels()) || dirNonEmpty(PluginPaths::ocrBin())) ++n;
	if (dirNonEmpty(PluginPaths::translateRoot())) ++n;
	if (dirNonEmpty(PluginPaths::root() / L"rack")) ++n;
	if (summary) {
		std::wstring t = Lang::get(L"setting.pluginsSummary");
		auto pos = t.find(L"%1");
		if (pos != std::wstring::npos) t.replace(pos, 2, std::to_wstring(n));
		summary->setText(t);
	}
}

void WinSettingPlugins::build()
{
	// 注：滚动已由外层 WinSetting 的内容 ScrollerBox 统一管理，本页不再自建滚动容器。
	SettingUi::sectionHeader(this, Lang::get(L"setting.plugins"),
		Lang::get(L"setting.pluginsDesc"), Lang::get(L"setting.pluginsTip"));

	// 卡片放进可伸缩的滚动区，底部「自定义插件目录 / 打开组件目录」这一行
	// 才会像历史记录页的「打开历史目录」一样始终贴底。
	auto* listScroll = makeChild<Ling::ScrollerBox>();
	listScroll->setWidthPercent(100.f);
	listScroll->setFlexGrow(1.f);
	listScroll->setFlexShrink(1.f);
	listScroll->setScrollBarVisible(false);
	listScroll->content->setFlexDirection(Ling::FlexDirection::Column);
	listScroll->content->setWidthPercent(100.f);
	auto* cardsHost = listScroll->content;

	// —— 离线文字识别（标题行内嵌模型档位下拉，选中项决定下载目标与安装态）——
	auto ocr = makePack(cardsHost, Lang::get(L"setting.plugOcrTitle"), Lang::get(L"setting.plugOcrDesc"));
	ocrBadgeRow = ocr.badgeRow;
	ocrProgress = ocr.progress;
	ocrVariantIdx = Setting::get() ? Setting::get()->getOcrPackVariant() : 1;
	{
		auto* sel = SettingUi::selectDdl(ocr.titleRow,
			{ Lang::get(L"setting.plugOcrTiny"), Lang::get(L"setting.plugOcrSmall") },
			std::clamp(ocrVariantIdx, 0, 1),
			[this](int i, const std::wstring&) {
				this->ocrVariantIdx = i;
				if (Setting::get()) Setting::get()->setOcrPackVariant(i);
				LwPpOcrEngine::release();   // 换档要重建引擎
				this->refreshStatus();
			});
		sel->setWidth(kTitleDdlW);
		sel->setMarginLeft(6.f);
		sel->setFlexShrink(0.f);
		sel->setBorder(0.f, 0);
		for (auto& c : sel->children) {
			if (auto* lab = castAs<Ling::Label>(c.get())) {
				lab->setColor(SettingTheme::textSecondary);
				break;
			}
		}
	}
	ocr.dlBtn->onClick.add([this](Ling::Button*) { this->startOcrDownload(); });
	ocr.delBtn->onClick.add([this](Ling::Button*) {
		// 有更新时这个位置是绿色刷新钮：点击直接更新；否则仍是删除
		if (cards.size() > CardOcr && cards[CardOcr].update) this->startOcrDownload();
		else this->deleteCard(CardOcr);
	});
	cards.push_back({ ocr.card, ocr.dlBtn, ocr.delBtn, false, false, false });

	// —— 离线翻译（标题行内嵌语言包下拉，选中项决定下载目标与安装态）——
	auto tr = makePack(cardsHost, Lang::get(L"setting.plugTransTitle"), Lang::get(L"setting.plugTransDesc"));
	trBadgeRow = tr.badgeRow;
	trProgress = tr.progress;
	{
		std::vector<std::wstring> labels, sizes;
		labels.reserve(kTranslatePackCount);
		sizes.reserve(kTranslatePackCount);
		for (const auto& p : kTranslatePacks) {
			labels.push_back(Lang::get(p.labelKey));
			sizes.push_back(p.sizeHint ? p.sizeHint : L"");
		}
		// 下拉里装下全部语言包（默认只露 6 行，其余滚轮查看），并带搜索框：
		// 按语言名 / 拼音首字母 / 语言包 id（fr、de…）过滤。
		SettingUi::DdlPopupOptions popupOpts;
		popupOpts.maxVisibleRows = kLangPackVisibleRows;
		popupOpts.searchable = true;
		popupOpts.searchPlaceholder = Lang::get(L"setting.plugLangSearch");
		popupOpts.noMatchKey = L"setting.plugLangNoMatch";
		popupOpts.searchKeys.reserve(kTranslatePackCount);
		for (const auto& p : kTranslatePacks) popupOpts.searchKeys.emplace_back(p.id);
		auto* sel = SettingUi::selectDdl(tr.titleRow, labels, trPackIdx,
			[this](int i, const std::wstring&) {
				this->trPackIdx = i;
				this->refreshStatus();
			}, false, sizes, L"", popupOpts);
		// 右缘与上一张卡片的「模型档位」下拉对齐：两个标题文字宽度不同（中文差两个汉字，
		// 英文差得更多），按实测宽度差把语言包下拉补宽；标题反而更长时不缩窄。
		auto titleW = [this](const wchar_t* key) {
			const float d = (win->dpi > 0.f) ? win->dpi : 1.f;
			float w = 0.f;
			if (auto layout = Ling::D2D::makeTextLayout(Lang::get(key), SettingTheme::fontBase * d)) {
				DWRITE_TEXT_METRICS m{};
				if (SUCCEEDED(layout->GetMetrics(&m))) w = m.width / d;
			}
			return w;
		};
		const float extraW = (std::max)(0.f,
			titleW(L"setting.plugOcrTitle") - titleW(L"setting.plugTransTitle"));
		sel->setWidth(kTitleDdlW + extraW);
		sel->setMarginLeft(6.f);
		sel->setFlexShrink(0.f);
		sel->setBorder(0.f, 0);            // 无边框
		// 值文字改灰（值 Label 是按钮的第一个 Label 子节点，内部 Text 不是 Label）
		for (auto& c : sel->children) {
			if (auto* lab = castAs<Ling::Label>(c.get())) {
				lab->setColor(SettingTheme::textSecondary);
				break;
			}
		}
	}
	tr.dlBtn->onClick.add([this](Ling::Button*) { this->startTrDownload(); });
	tr.delBtn->onClick.add([this](Ling::Button*) {
		// 有更新时这个位置是绿色刷新钮：点击直接补齐缺失的共享语种识别模型；否则仍是删除
		if (cards.size() > CardTr && cards[CardTr].update) this->startTrDownload();
		else this->deleteCard(CardTr);
	});
	cards.push_back({ tr.card, tr.dlBtn, tr.delBtn, false, false, false });

	// —— SnowAir 晾衣架（Beta）：可从插件库下载/更新，安装后由 PluginHost 常驻加载 ——
	auto rack = makePack(cardsHost, Lang::get(L"setting.plugRackTitle"),
		Lang::get(L"setting.plugRackDesc"));
	rackProgress = rack.progress;
	rackBadgeRow = rack.badgeRow;
	rack.dlBtn->onClick.add([this](Ling::Button*) { this->startRackDownload(); });
	rack.delBtn->onClick.add([this](Ling::Button*) {
		// 有更新时这个位置是绿色刷新钮：点击直接更新；否则仍是删除
		if (cards.size() > CardRack && cards[CardRack].update) this->startRackDownload();
		else this->deleteCard(CardRack);
	});
	cards.push_back({ rack.card, rack.dlBtn, rack.delBtn, false, false, false });

	// —— 底部：左「自定义插件目录」方形按钮 +「打开组件目录」，右「已安装组件：N」
	//    （对齐截图历史页右下角的计数文案）——
	auto* row = makeChild<Ling::Node>();
	row->setFlexDirection(Ling::FlexDirection::Row);
	row->setWidthPercent(100.f);
	row->setAlignItems(Ling::Align::Center);
	row->setMarginTop(SettingTheme::blockGap);

	// 方形文件夹按钮：悬停提示「自定义插件目录」，点击后选目录并迁移已下载的组件。
	// 直接复用 btnOutline 工厂，高度与旁边「打开组件目录」完全一致（同一个 ctrlH），
	// 只把宽度收成方形、换成图标字体。
	auto* dirBtn = SettingUi::btnOutline(row, Icon::Folder, [this]() { this->choosePluginDir(); });
	dirBtn->setFontFamily(Icon::Family);
	dirBtn->setFontSize(16.f);
	dirBtn->setWidth(SettingTheme::ctrlH);
	dirBtn->setPadding(0.f, 0.f, 0.f, 0.f);
	dirBtn->setMarginRight(SettingTheme::sp2);
	// 与设置页其它悬停说明共用同一套气泡（无系统 tooltip 的 1 秒延迟）
	if (auto* ht = SettingUi::helpTip())
		ht->bind(dirBtn, Lang::get(L"setting.pluginsCustomDirTip"));

	SettingUi::btnOutline(row, Lang::get(L"setting.pluginsOpenDir"), []() {
		auto dir = PluginPaths::root();
		std::filesystem::create_directories(dir);
		ShellExecute(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
	});
	auto* spacer = row->makeChild<Ling::Node>();
	spacer->setFlexGrow(1.f);
	spacer->setFlexShrink(1.f);

	summary = row->makeChild<Ling::Label>();
	summary->setFontSize(SettingTheme::fontSm);
	summary->setColor(SettingTheme::textMuted);
	summary->setFlexShrink(0.f);
	summary->setMarginLeft(SettingTheme::sp3);

	refreshStatus();
	// 内容区只有外层 content 提供底部留白：清掉末尾元素的 marginBottom，使底部与左右一致。
	SettingUi::trimTrailingGap(this);
}

// 把回调切回 UI 线程（下载、迁移这类工作线程的回调都走这里）
namespace {
	void onUi(std::function<void()> fn)
	{
		if (auto* app = Ling::App::get()) app->dq.TryEnqueue(std::move(fn));
		else fn();
	}
}

// 选一个父目录作为插件的存放位置：真正的根目录固定收在 <所选目录>\SnowAir\plugin，
// 先把已下载的组件复制过去，成功了再切换配置并清理旧目录。
// 复制失败时旧目录保持原样、配置不变，不会出现"组件只搬了一半"的坏状态。
// 复制动辄几百 MB，必须放到后台线程：同步做会把 UI 线程堵死（窗口「未响应」，用户只能
// 强杀，而配置是复制成功后才写的，于是重启又回到默认目录）。卸载/重新加载插件仍留在
// UI 线程 —— 销毁、创建窗口只能在窗口线程做。
void WinSettingPlugins::choosePluginDir()
{
	namespace fs = std::filesystem;
	auto* s = Setting::get();
	if (!s || migrating) return;

	// 下载中改目录会让正在写入的组件被搬走/复制成不完整的文件
	for (const auto& c : cards) {
		if (!c.busy) continue;
		SettingUi::ConfirmDialog::ask(win, Lang::get(L"setting.pluginsDirBusy"), nullptr,
			Lang::get(L"setting.confirm"), L"", true);
		return;
	}

	const fs::path oldRoot = PluginPaths::root();
	std::wstring initial = pluginParentFor(oldRoot).wstring();
	{
		std::error_code ec;
		if (!fs::is_directory(fs::path{ initial }, ec)) initial = s->getDataPath().wstring();
	}
	const std::wstring picked = pickFolder(win->hwnd, initial);
	if (picked.empty()) return;   // 取消

	// 用户选的是「放插件的父目录」，真正的根目录统一收进 <父目录>\SnowAir\plugin：
	// 只在自己这一层里建目录、搬组件，父目录（哪怕就是桌面、文档）里用户自己的文件
	// 永远不会被当成插件组件搬走或删掉。
	const fs::path pickedPath{ picked };
	const fs::path newRoot = pluginRootUnder(pickedPath);
	// 规范化后按 Windows 规则做大小写无关比较（path 自身的 == / lexically_relative
	// 是大小写敏感的，C:\Foo 与 c:\foo 会被当成两个目录；见 pathKey）
	const std::wstring oldKey = pathKey(oldRoot);
	const std::wstring pickedKey = pathKey(pickedPath);
	const std::wstring newKey = pathKey(newRoot);
	// 已经就是这里（比如对话框停在当前根目录上直接点确定）：固定下来即可，不迁移
	if (!oldKey.empty() && (pickedKey == oldKey || newKey == oldKey)) {
		s->setPluginDir(oldRoot.wstring());
		return;
	}

	// 不能选当前插件目录的子目录：否则会把自己复制进自己
	if (!oldKey.empty() && sameOrInside(newKey, oldKey)) {
		SettingUi::ConfirmDialog::ask(win, Lang::get(L"setting.pluginsDirNested"), nullptr,
			Lang::get(L"setting.confirm"), L"", true);
		return;
	}

	// 先把目标目录建出来：没写权限（Program Files 之类）在这一步就报出来，
	// 不会走到「搬到一半失败」。
	{
		std::error_code ec;
		std::filesystem::create_directories(newRoot, ec);
		if (ec) {
			SettingUi::ConfirmDialog::ask(win, Lang::get(L"setting.pluginsDirCreateFailed"), nullptr,
				Lang::get(L"setting.confirm"), L"", true);
			return;
		}
	}

	// 先解除引擎/插件对 DLL 的占用（否则旧目录里的 dll 搬不动、也删不掉）
	LwPpOcrEngine::release();
	BergamotEngine::release();
	PluginHost::instance().shutdown();

	// 搬运放后台：底部计数行显示「正在迁移中... 42%」（逐字点 + 百分比），窗口照常响应
	migrating = true;
	startDots(summary, Lang::get(L"setting.pluginsDirMoving"), L" 0%");
	auto setMovingPct = [this](unsigned pct) {
		if (!dotsRunning) return;   // 已结束（或页面已关闭），不再覆盖计数行
		dotsSuffix = L" " + std::to_wstring(pct) + L"%";
		applyDots();
	};

	auto weak = getWeakThis();
	std::thread([this, weak, oldRoot, newRoot, setMovingPct]() {
		const std::wstring failed = copyPluginComponents(oldRoot, newRoot,
			[this, weak, setMovingPct](unsigned pct, uint64_t, uint64_t) {
				onUi([this, weak, setMovingPct, pct]() {
					if (!weak.lock()) return;   // 页面已关闭：不再操作界面
					setMovingPct(pct);
				});
			});
		onUi([this, weak, failed, oldRoot, newRoot]() {
			// 插件无论成败都要重新加载：失败仍从旧目录，成功从新目录
			if (failed.empty()) {
				if (auto* st = Setting::get()) st->setPluginDir(newRoot.wstring());
			}
			PluginHost::instance().init();

			// 页面可能已经关掉：只有还活着才碰 this
			if (auto keepAlive = weak.lock()) {
				migrating = false;
				stopDots();
				refreshStatus();   // 计数行恢复成「已安装组件：N」
				if (!failed.empty()) {
					SettingUi::ConfirmDialog::ask(win,
						fillArg(Lang::get(L"setting.pluginsDirMoveFailed"), failed), nullptr,
						Lang::get(L"setting.confirm"), L"", true);
				}
			}

			// 旧目录在后台清理（dll 已卸载，删不掉的留着，不影响新目录）
			if (failed.empty())
				std::thread([oldRoot]() { removePluginComponents(oldRoot); }).detach();
		});
	}).detach();
}

// 鼠标移动：光标落在哪张卡片上就显示哪张卡片的按钮，其余隐藏。
// 未安装 → 下载；已安装 → 删除；下载中 → 常驻显示进度按钮。
void WinSettingPlugins::updateHover(POINT pos)
{
	for (auto& c : cards) {
		if (!c.card) continue;
		if (c.busy) {
			if (c.dlBtn) c.dlBtn->setVisible(true);
			if (c.delBtn) c.delBtn->setVisible(false);
			continue;
		}
		const bool inside = c.card->isPosIn(pos);
		const bool showDel = inside && c.installed && c.delBtn != nullptr;
		const bool showDl = inside && !c.installed && c.offer && c.dlBtn != nullptr;
		if (c.dlBtn) { if (showDl) c.dlBtn->setVisible(true); else c.dlBtn->setVisible(false); }
		if (c.delBtn) { if (showDel) c.delBtn->setVisible(true); else c.delBtn->setVisible(false); }
	}
}

void WinSettingPlugins::startOcrDownload()
{
	if (cards.size() < 3) return;
	if (migrating) return;            // 目录迁移中：别往即将被清掉的旧目录里写组件
	if (cards[CardOcr].busy) return;   // 下载中再点不重开（按钮此时显示进度）

	// 本次要更新的档位：当前选中的，外加**另一个已装过的档位**。
	// 两档都装过却只更新一处时，另一档会继续显示"可更新"，用户会以为没更成功；
	// 所以一次点击把所有已装档位一起更到最新。
	std::vector<OcrPackVariant> queue;
	const OcrPackVariant sel = OcrPack::clampVariant(ocrVariantIdx);
	queue.push_back(sel);
	for (int i = 0; i < OcrPack::kCount; ++i) {
		const OcrPackVariant v = OcrPack::clampVariant(i);
		if (v == sel) continue;
		// 只看"模型装过没有"：运行时目录是两档共用的，若把运行时算进来，
		// 首次下载某一档时另一档也会被误判成已装而顺带下载它的模型。
		// isInstalled 在有新版本时返回 false，所以"装过但过期"要连 hasOutdated 一起看。
		auto& mm = OcrModelManager::instance();
		if (mm.isInstalled(v) || mm.hasOutdated(v))
			queue.push_back(v);
	}

	CardSlot& c = cards[CardOcr];
	c.busy = true;
	c.offer = false;
	if (c.delBtn) c.delBtn->setVisible(false);
	if (c.dlBtn) c.dlBtn->setVisible(true);          // 下载中按钮常驻显示进度
	if (ocrBadgeRow) ocrBadgeRow->hide();
	setCardProgress(c, 0.f);
	startDots(ocrProgress, Lang::get(L"setting.plugDownloading"));

	auto weak = getWeakThis();
	const float slots = (float)std::max<size_t>(1, queue.size());
	// 逐个档位串行：每个档位内部仍是"运行时 0~50% → 模型 50~100%"，
	// 整体进度按档位数均分，避免并行时进度条互相覆盖。
	auto next = std::make_shared<std::function<void(size_t)>>();
	*next = [this, weak, queue, slots, next](size_t idx) {
		if (!weak.lock() || cards.size() < 3) return;
		if (idx >= queue.size()) {
			// 装好离线文字识别：默认识别模型切到 PP-OCRv6（组件被删时运行时会自动回落系统 OCR）
			if (auto* s = Setting::get()) s->setOcrEngine(0);
			finishDownload(CardOcr, {});
			return;
		}
		const OcrPackVariant v = queue[idx];
		OcrRuntimeManager::instance().download(v,
			[this, weak, idx, slots](float p) {
				onUi([this, weak, idx, slots, p]() {
					if (!weak.lock() || cards.size() < 3) return;
					setCardProgress(cards[CardOcr], ((float)idx + 0.5f * p) / slots);
				});
			},
			[this, weak, idx, slots, next, v](bool ok, std::wstring err) {
				onUi([this, weak, ok, err, idx, slots, next, v]() {
					if (!weak.lock() || cards.size() < 3) return;
					if (!ok) { finishDownload(CardOcr, err); return; }
					setCardProgress(cards[CardOcr], ((float)idx + 0.5f) / slots);
					OcrModelManager::instance().download(v,
						[this, weak, idx, slots](float p) {
							onUi([this, weak, idx, slots, p]() {
								if (!weak.lock() || cards.size() < 3) return;
								setCardProgress(cards[CardOcr], ((float)idx + 0.5f + 0.5f * p) / slots);
							});
						},
						[this, weak, idx, next](bool ok2, std::wstring err2) {
							onUi([this, weak, ok2, err2, idx, next]() {
								if (!weak.lock()) return;
								if (!ok2) { finishDownload(CardOcr, err2); return; }
								(*next)(idx + 1);   // 下一档
							});
						});
				});
			});
	};
	(*next)(0);
}

void WinSettingPlugins::startTrDownload()
{
	if (cards.size() < 3) return;
	if (migrating) return;            // 目录迁移中：别往即将被清掉的旧目录里写组件
	if (cards[CardTr].busy) return;   // 下载中再点不重开（按钮此时显示进度）
	CardSlot& c = cards[CardTr];
	c.busy = true;
	c.offer = false;
	if (c.delBtn) c.delBtn->setVisible(false);
	if (c.dlBtn) c.dlBtn->setVisible(true);
	if (trBadgeRow) trBadgeRow->hide();
	setCardProgress(c, 0.f);
	// 进度行带语言包名（正在下载「英语」...）
	startDots(trProgress, Lang::get(L"setting.plugDownloading") + L"「"
		+ Lang::get(kTranslatePacks[trPackIdx].labelKey) + L"」");

	const std::wstring packId = kTranslatePacks[trPackIdx].id;
	auto weak = getWeakThis();
	TranslateModelManager::instance().download(packId,
		[this, weak](const TranslateModelManager::DownloadProgress& dp) {
			onUi([this, weak, dp]() {
				if (!weak.lock() || cards.size() < 3) return;
				setCardProgress(cards[CardTr], dp.overall);
				setDownloadStage(dp.stage, dp.item, dp.got, dp.total);
			});
		},
		[this, weak](bool ok, std::wstring err) {
			onUi([this, weak, ok, err]() {
				if (!weak.lock()) return;
				finishDownload(CardTr, ok ? std::wstring{} : err);
			});
		});
}

void WinSettingPlugins::setCardProgress(CardSlot& c, float p)
{
	if (!c.dlBtn) return;
	int pct = (int)(p * 100.f + 0.5f);
	if (pct < 0) pct = 0;
	if (pct > 100) pct = 100;
	// 数字要默认 UI 字体（图标字体没有数字字形）
	c.dlBtn->setFontFamily(L"");
	c.dlBtn->setFontSize(12.f);
	c.dlBtn->setText(std::to_wstring(pct) + L"%");
}

namespace {
	std::wstring fmtMb(uint64_t bytes)
	{
		wchar_t buf[40]{};
		swprintf_s(buf, 40, L"%.1f MB", (double)bytes / (1024.0 * 1024.0));
		return buf;
	}
}

// 进度行文案：按钮始终是整体百分比，这里告诉用户"现在在下什么/解压到哪一步"
void WinSettingPlugins::setDownloadStage(int stage, const std::wstring& item, uint64_t got, uint64_t total)
{
	std::wstring text;
	switch (stage) {
	case 0:  text = Lang::get(L"setting.plugStageDlEngine"); break;
	case 1:  text = Lang::get(L"setting.plugStageExEngine"); break;
	case 3:  text = Lang::get(L"setting.plugStageExPack");   break;
	default: text = Lang::get(L"setting.plugStageDlPack");   break;
	}
	if (!item.empty()) text += L" " + item;
	// 只有下载阶段有字节数可报；解压没有细分进度
	if ((stage == 0 || stage == 2) && (got > 0 || total > 0)) {
		text += L" " + fmtMb(got);
		if (total > 0) text += L" / " + fmtMb(total);
	}
	setDotsPrefix(text);
}

void WinSettingPlugins::setDotsPrefix(const std::wstring& prefix)
{
	if (!dotsRunning) return;
	dotsPrefix = prefix;
	dotsSuffix.clear();
	applyDots();
}

void WinSettingPlugins::finishDownload(int idx, const std::wstring& err)
{
	if (idx < 0 || idx >= (int)cards.size()) return;
	stopDots();
	CardSlot& c = cards[idx];
	c.busy = false;
	if (c.dlBtn) {
		c.dlBtn->setFontFamily(Icon::Family);
		c.dlBtn->setFontSize(18.f);
		c.dlBtn->setText(Icon::Download);
		c.dlBtn->setVisible(false);
	}
	Ling::Label* lab = (idx == CardOcr) ? ocrProgress
		: (idx == CardTr) ? trProgress
		: (idx == CardRack) ? rackProgress
		: nullptr;
	if (lab) {
		if (err.empty()) lab->hide();
		else { lab->setText(err); lab->show(); }   // 失败：进度行改显错误
	}
	refreshStatus();
	// 刷新后按当前光标位置重算按钮显隐
	POINT pt{}; GetCursorPos(&pt); ScreenToClient(win->hwnd, &pt);
	updateHover(pt);
}

void WinSettingPlugins::startRackDownload()
{
	if (cards.size() < 3) return;
	if (migrating) return;            // 目录迁移中：别往即将被清掉的旧目录里写组件
	CardSlot& c = cards[CardRack];
	if (c.busy) return;
	c.busy = true;
	c.offer = false;
	if (c.delBtn) c.delBtn->setVisible(false);
	if (c.dlBtn) c.dlBtn->setVisible(true);
	if (rackBadgeRow) rackBadgeRow->hide();
	setCardProgress(c, 0.f);
	const std::wstring title = Lang::get(L"setting.plugRackTitle");
	startDots(rackProgress, Lang::get(L"setting.plugDownloading") + L"「" + title + L"」");

	// 先记录安装前是否已有插件，用来区分“新装 / 重装”和“更新”。
	const bool wasInstalled = PluginHost::instance().rackInstalled();
	// 先卸载已加载的插件，释放 rack.dll；下载/解压/复制全部在后台线程做
	PluginHost::instance().shutdown();

	// 固定资源名：/releases/latest/download/SnowAir-Rack.zip 永远指向最新 release。
	// 和主程序更新下载 SnowAir-Lite.exe 一样，只认这一条链接；不再按版本号拼 URL，
	// 更不能用写死的旧版本兜底。
	const std::wstring latestKnown = Update::rackLatestVersion();
	const std::wstring fixedUrl = kRackLatestUrl;

	auto weak = getWeakThis();
	std::thread([this, weak, title, fixedUrl, latestKnown, wasInstalled]() {
		const auto root = PluginPaths::root();
		const auto zip = root / L"_rack_download.zip";
		const auto stage = root / L"_rack_stage";
		std::error_code ec;
		std::filesystem::create_directories(root, ec);
		cleanupRackBackups(root);
		RunLog::info(wfmt(L"rack update: start latestKnown=%s root=%s",
			latestKnown.empty() ? L"unknown" : latestKnown.c_str(), root.c_str()));

		auto progress = [this, weak, title](uint64_t got, uint64_t total) {
			onUi([this, weak, title, got, total]() {
				if (!weak.lock() || cards.size() < 3) return;
				const float p = total > 0 ? 0.9f * (float)got / (float)total : 0.f;
				setCardProgress(cards[CardRack], p);
				std::wstring text = Lang::get(L"setting.plugDownloading") + L"「" + title + L"」";
				if (total > 0) text += L" " + fmtMb(got) + L" / " + fmtMb(total);
				setDotsPrefix(text);
			});
		};
		// 只重试这一条最新版固定地址；不退回版本号 URL，更不退回写死的旧版本。
		bool downloaded = SnowHttp::downloadFile(fixedUrl, zip, progress, 2);
		RunLog::info(wfmt(L"rack update: primary download %s", downloaded ? L"ok" : L"failed"));

		bool ok = downloaded;
		std::wstring err;
		if (!downloaded) {
			err = Lang::get(L"setting.plugRackDownloadFailed");
		}
		else {
			onUi([this, weak, title]() {
				if (!weak.lock() || cards.size() < 3) return;
				setCardProgress(cards[CardRack], 0.95f);
				setDotsPrefix(Lang::get(L"setting.plugRackInstalling") + L"「" + title + L"」");
			});
			const bool extracted = extractRackPackage(zip, stage);
			RunLog::info(wfmt(L"rack update: extract %s", extracted ? L"ok" : L"failed"));
			ok = extracted && copyRackTree(stage / L"rack", root / L"rack");
			RunLog::info(wfmt(L"rack update: install %s", ok ? L"ok" : L"failed"));
			if (!ok) err = Lang::get(L"setting.plugRackInstallFailed");
		}
		std::filesystem::remove(zip, ec);
		std::filesystem::remove_all(stage, ec);

		onUi([this, weak, ok, err, wasInstalled]() mutable {
			// 安装成功就地在当前进程重新加载新版本（失败时也 init，恢复回滚后的旧版本）。
			// 每次新装 / 重装都重置提示状态；更新保持已提示状态，不弹提示。
			if (ok) {
				if (auto* st = Setting::get()) {
					st->setRackFlag(L"rack.install_seen", wasInstalled);
				}
			}
			PluginHost::instance().init();
			RunLog::info(wfmt(L"rack update: reload version=%s result=%s",
				PluginHost::instance().rackVersion().c_str(), ok ? L"ok" : L"failed"));
			if (!weak.lock()) return;
			finishDownload(CardRack, ok ? std::wstring{} : err);
		});
	}).detach();
}

void WinSettingPlugins::deleteCard(int idx)
{
	if (idx < 0 || idx >= (int)cards.size()) return;
	if (migrating) return;   // 目录迁移中：别和后台搬运抢同一个目录
	std::wstring msg;
	if (idx == CardOcr) msg = Lang::get(L"setting.plugDelOcrConfirm");
	else if (idx == CardTr) msg = Lang::get(L"setting.plugDelTrConfirm");
	else if (idx == CardRack) msg = Lang::get(L"setting.plugDelRackConfirm");
	else return;
	auto weak = getWeakThis();
	SettingUi::ConfirmDialog::ask(win, msg, [this, weak, idx](bool ok) {
		if (!ok || !weak.lock()) return;
		if (idx == CardOcr) {
			const OcrPackVariant v = OcrPack::clampVariant(ocrVariantIdx);
			OcrModelManager::instance().uninstall(v);
			// 运行时为各档共用：另一档仍在则保留，不要删除仍可用的文件
			const OcrPackVariant other = v == OcrPackVariant::Small ? OcrPackVariant::Tiny : OcrPackVariant::Small;
			auto& mm = OcrModelManager::instance();
			// 旧发布号的模型文件仍可用，isInstalled 为 false 时还要看 hasOutdated。
			if (!mm.isInstalled(other) && !mm.hasOutdated(other))
				OcrRuntimeManager::instance().uninstall(v);
		}
		else if (idx == CardTr) {
			TranslateModelManager::instance().uninstallPack(kTranslatePacks[trPackIdx].id);
		}
		else if (idx == CardRack) {
			PluginHost::instance().uninstallRack();
		}
		refreshStatus();
		POINT pt{}; GetCursorPos(&pt); ScreenToClient(win->hwnd, &pt);
		updateHover(pt);
	});
}

void WinSettingPlugins::startDots(Ling::Label* lab, const std::wstring& prefix, const std::wstring& suffix)
{
	dotsLabel = lab;
	dotsPrefix = prefix;
	dotsSuffix = suffix;
	dotsPhase = 0;
	dotsRunning = true;
	applyDots();
	if (lab) lab->show();
	win->setTimer(kDotsIntervalMs, kDotsTimerId);
}

void WinSettingPlugins::stopDots()
{
	if (!dotsRunning && !dotsLabel) return;
	dotsRunning = false;
	win->killTimer(kDotsTimerId);
	dotsLabel = nullptr;
	dotsPrefix.clear();
	dotsSuffix.clear();
}

void WinSettingPlugins::applyDots()
{
	if (!dotsLabel) return;
	static const wchar_t* kDots[] = { L"", L".", L"..", L"..." };
	dotsLabel->setText(dotsPrefix + kDots[dotsPhase % 4] + dotsSuffix);
}
