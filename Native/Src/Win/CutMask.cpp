#include "pch.h"
#include <climits>
#include <dwmapi.h>
// 顺序有讲究：oleacc.h 必须在 UIAutomation*.h 之前，否则 ITextProvider 会重复定义
#include <oleacc.h>
#include <UIAutomationClient.h>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <include/Ling.h>
#include "CutMask.h"
#include "WinCap.h"
#include "ImageTransform.h"
#include "ShadowBlur.h"
#include "InfoBarPlacement.h"
#include "../Setting.h"
#include "../Tool/DpiUtil.h"
#include "../Tool/ToolSub.h"
#include "../Tool/ToolColorPanel.h"
#include "../Tool/ColorSwatch.h"
#include "../Tool/ToolbarTheme.h"
#include "../Tool/ToolbarChrome.h"
#include "../Tool/IconCodes.h"
using namespace Microsoft::WRL;

namespace {
	// 选区信息栏的圆角/投影不属于某个标注工具，用独立的记忆槽。
	constexpr wchar_t kSelStyleTool[] = L"selection";
	constexpr wchar_t kSelRadiusKey[] = L"radius";
	constexpr wchar_t kSelRadiusLastKey[] = L"radiusLast";
	constexpr wchar_t kSelShadowKey[] = L"shadow";
	constexpr wchar_t kSelShadowColorKey[] = L"shadowColor";

	bool rememberSelectionStyle()
	{
		auto* s = Setting::get();
		return s && s->getRememberToolStyle();
	}

	bool isCloaked(HWND hwnd)
	{
		BOOL cloaked = FALSE;
		return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked;
	}

	bool isDesktopOrShell(HWND hwnd)
	{
		wchar_t cls[256]{};
		const int n = GetClassNameW(hwnd, cls, 256);
		if (n <= 0) return false;
		return wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0
			|| wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0;
	}

	bool isOwnProcess(HWND hwnd)
	{
		DWORD pid = 0;
		GetWindowThreadProcessId(hwnd, &pid);
		return pid != 0 && pid == GetCurrentProcessId();
	}

	D2D1_RECT_F clientRectFromScreen(const RECT& screen, Ling::WinBase* win)
	{
		float l = (float)(screen.left - win->x);
		float t = (float)(screen.top - win->y);
		float r = (float)(screen.right - win->x);
		float b = (float)(screen.bottom - win->y);
		l = std::clamp(l, 0.f, (float)win->w);
		t = std::clamp(t, 0.f, (float)win->h);
		r = std::clamp(r, 0.f, (float)win->w);
		b = std::clamp(b, 0.f, (float)win->h);
		return D2D1::RectF(l, t, r, b);
	}

	// 无障碍（UIA）客户端对象：每个查询线程一份（查询跑在工作线程上，按线程建最省事也最安全）
	struct UiaCtx
	{
		IUIAutomation* automation{ nullptr };
		IUIAutomation2* automation2{ nullptr };            // 只为按剩余预算设调用超时（可能为空）
		IUIAutomationCacheRequest* cacheRequest{ nullptr };

		void init()
		{
			if (automation) return;
			if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
				IID_IUIAutomation, reinterpret_cast<void**>(&automation))) || !automation)
				return;
			// 超时能力（IUIAutomation2）：下钻每次跨进程调用前按剩余预算设连接/事务超时，
			// 一个卡住的提供者就吃不满整轮预算。拿不到就退化成"只有整轮 wall-clock 预算"。
			automation->QueryInterface(IID_IUIAutomation2, reinterpret_cast<void**>(&automation2));
			// 缓存请求 = 下钻的全部成本模型，三件事一起定：
			//  · 范围只要"元素自身 + 一层子节点"：逐层展开才有机会在看到巨额子节点列表时提前收手，
			//    一上来就要整棵子树等于把整页节点的编码成本一次付清；
			//  · 视图用 Control：下钻的目标是"用户能操作/看到的那一层"，纯布局包装节点不在这个视图里；
			//  · 矩形、屏幕外、控件类型三个属性随缓存带回：逐层展开全部读本地值，不再逐节点跨进程往返。
			if (SUCCEEDED(automation->CreateCacheRequest(&cacheRequest)) && cacheRequest) {
				cacheRequest->AddProperty(UIA_BoundingRectanglePropertyId);
				cacheRequest->AddProperty(UIA_IsOffscreenPropertyId);
				cacheRequest->AddProperty(UIA_ControlTypePropertyId);
				cacheRequest->put_TreeScope((TreeScope)(TreeScope_Element | TreeScope_Children));
				// 缓存只复用矩形等属性，节点本身还要继续展开，故保留完整引用模式
				cacheRequest->put_AutomationElementMode(AutomationElementMode_Full);
				IUIAutomationCondition* controlView{ nullptr };
				if (SUCCEEDED(automation->get_ControlViewCondition(&controlView)) && controlView) {
					cacheRequest->put_TreeFilter(controlView);
					controlView->Release();
				}
			}
		}
	};

	// thread_local 的 UIA 实例故意不释放：线程退到进程尾部时释放，反而容易与 COM 关闭顺序冲突
	UiaCtx& uiaCtx()
	{
		thread_local UiaCtx* ctx = []() { auto* c = new UiaCtx(); c->init(); return c; }();
		return *ctx;
	}

	bool rectContainsPt(const RECT& r, POINT pt)
	{
		return pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom;
	}

	/** b 完全落在 a 里（用于判断祖先容器） */
	bool rectContainsRect(const RECT& a, const RECT& b)
	{
		return b.left >= a.left && b.top >= a.top && b.right <= a.right && b.bottom <= a.bottom;
	}

	RECT monitorRectAt(POINT screen)
	{
		HMONITOR mon = MonitorFromPoint(screen, MONITOR_DEFAULTTONEAREST);
		MONITORINFO mi{ sizeof(MONITORINFO) };
		if (mon && GetMonitorInfo(mon, &mi)) return mi.rcMonitor;
		return RECT{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
	}

	bool hwndBounds(HWND hwnd, RECT& out)
	{
		if (!hwnd) return false;
		if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &out, sizeof(out)))
			&& out.right - out.left >= 4 && out.bottom - out.top >= 4)
			return true;
		return GetWindowRect(hwnd, &out)
			&& out.right - out.left >= 4 && out.bottom - out.top >= 4;
	}

	LONGLONG rectArea(const RECT& r)
	{
		const LONGLONG w = (std::max)(0L, r.right - r.left);
		const LONGLONG h = (std::max)(0L, r.bottom - r.top);
		return w * h;
	}

	bool rectValid(const RECT& r) { return r.right > r.left && r.bottom > r.top; }

	bool rectEqual(const RECT& a, const RECT& b)
	{
		return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
	}

	/** 相交；没有交集返回零矩形（调用方用 rectValid 判掉）。 */
	RECT intersectRect(const RECT& a, const RECT& b)
	{
		RECT r{ (std::max)(a.left, b.left), (std::max)(a.top, b.top),
			(std::min)(a.right, b.right), (std::min)(a.bottom, b.bottom) };
		if (!rectValid(r)) return RECT{ 0, 0, 0, 0 };
		return r;
	}

	RECT hwndBoundsRect(HWND hwnd)
	{
		RECT r{};
		hwndBounds(hwnd, r);
		return r;
	}

	/** 整块级大框判定（按覆盖比例）：宽高都到参考区 4/5 才算。
	 *  不能用"宽高都近乎全尺寸"：实测命中测试与下钻都会给出几乎铺满内容区（如 2537×914 对 2552×914）
	 *  的盒子，只差十几像素 → 整页盒被当成具体元素发布，屏幕上就是画一个巨大的"莫须有框"，
	 *  而且本该接管的下钻分支永远走不到。真正的具体元素几乎不可能同时占满两维。 */
	bool isPageLevelRect(const RECT& r, const RECT& refBase)
	{
		if (!rectValid(r) || !rectValid(refBase)) return false;
		return (r.right - r.left) >= (refBase.right - refBase.left) * 4 / 5
			&& (r.bottom - r.top) >= (refBase.bottom - refBase.top) * 4 / 5;
	}

	/** 自家进程里的"工具类浮窗"：截图遮罩 / 工具条 / 下拉浮层 / 结果窗等一律带 WS_EX_TOOLWINDOW；
	 *  设置中心是普通窗口（无该扩展样式）。查找元素只应排除前者，后者是真实界面，应能命中。 */
	bool isOwnToolWindow(HWND hwnd)
	{
		if (!isOwnProcess(hwnd)) return false;
		return (GetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0;
	}

	// ---------------- 1) 会话级桌面快照 ----------------
	// 同一次截图会话里，窗口几何基本稳定。以前每次悬停都重新枚举顶层窗、逐个查 DWM 属性、
	// 再枚举一遍子窗，鼠标一动就重复几十上百次跨进程调用；现在这份结果按会话缓存，查询时
	// 只做本地矩形比对，桌面快照过期再重建。
	constexpr ULONGLONG kSnapshotTtlMs{ 400 };   // 新窗口/弹层出现后最多这么久能被看到
	constexpr ULONGLONG kTreeTtlMs{ 700 };        // 无障碍树空闲超过这么久就重建一次
	constexpr size_t kMaxCachedTrees{ 3 };
	constexpr size_t kMaxTreeNodes{ 12000 };
	// UIA 提供者超时（UIA_E_TIMEOUT）：目标进程刚被无障碍查询唤醒时常见，值得补一次
	constexpr HRESULT kUiaTimeout = static_cast<HRESULT>(0x80131505u);

	// 最新请求序号 / 缓存代次：新请求或取消都会推进它们，正在跑的查询据此提前收手
	std::atomic<uint64_t> g_latestQuerySeq{ 0 };
	std::atomic<uint64_t> g_cacheGeneration{ 0 };

	struct ChildWin {
		HWND hwnd{ nullptr };
		RECT rect{};
		int depth{ 0 };
	};

	struct WinEntry {
		HWND hwnd{ nullptr };
		RECT bounds{};
		int cloaked{ -1 };                   // -1 未判定 / 0 正常 / 1 被 DWM 隐藏
		bool childrenScanned{ false };
		std::vector<ChildWin> children;
	};

	struct DesktopSnapshot {
		std::vector<WinEntry> windows;       // 顺序 = 枚举顺序 = Z 序（前 -> 后）
		HWND exclude{ nullptr };
		ULONGLONG stamp{ 0 };
		bool valid{ false };
	};

	// 只由元素查询工作线程访问，故不加锁
	DesktopSnapshot& desktopSnapshot()
	{
		static DesktopSnapshot snap;
		return snap;
	}

	/** 建快照时的廉价过滤：DWM 遮挡查询很贵，留到真正命中候选时再做。 */
	bool isBadWindowCheap(HWND hwnd, HWND exclude)
	{
		if (!hwnd || hwnd == exclude) return true;
		if (isOwnToolWindow(hwnd)) return true;
		if (!IsWindowVisible(hwnd) || IsIconic(hwnd) || isDesktopOrShell(hwnd)) return true;
		return (GetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_TRANSPARENT) != 0;
	}

	void buildDesktopSnapshot(DesktopSnapshot& snap, HWND exclude)
	{
		snap.windows.clear();
		snap.exclude = exclude;
		struct Ctx {
			DesktopSnapshot* snap;
			HWND exclude;
		} c{ &snap, exclude };
		EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
			auto* cc = reinterpret_cast<Ctx*>(lp);
			if (isBadWindowCheap(hwnd, cc->exclude)) return TRUE;
			// 这里只用 GetWindowRect：DWM 的可见框查询留到真正命中时再做，
			// 否则每次重建都要对整桌面的窗口各来一次 DWM 往返。
			RECT r{};
			if (!GetWindowRect(hwnd, &r) || !rectValid(r)) return TRUE;
			WinEntry e;
			e.hwnd = hwnd;
			e.bounds = r;
			cc->snap->windows.push_back(std::move(e));
			return TRUE;
		}, reinterpret_cast<LPARAM>(&c));
		snap.stamp = GetTickCount64();
		snap.valid = true;
	}

	/** 快照里 Z 序最靠前的命中窗；命中的候选才去查 DWM 遮挡，结果随快照一起记下。 */
	WinEntry* topWindowAt(POINT pt, HWND exclude)
	{
		auto& snap = desktopSnapshot();
		const ULONGLONG now = GetTickCount64();
		if (!snap.valid || snap.exclude != exclude || now - snap.stamp > kSnapshotTtlMs)
			buildDesktopSnapshot(snap, exclude);
		for (auto& w : snap.windows) {
			if (!rectContainsPt(w.bounds, pt)) continue;
			if (!IsWindow(w.hwnd)) continue;
			if (w.cloaked < 0) w.cloaked = isCloaked(w.hwnd) ? 1 : 0;
			if (w.cloaked) continue;
			return &w;
		}
		return nullptr;
	}

	void scanChildWindows(WinEntry& w)
	{
		w.childrenScanned = true;
		struct Ctx {
			HWND top;
			std::vector<ChildWin>* out;
		} c{ w.hwnd, &w.children };
		EnumChildWindows(w.hwnd, [](HWND child, LPARAM lp) -> BOOL {
			auto* cc = reinterpret_cast<Ctx*>(lp);
			if (!IsWindowVisible(child)) return TRUE;
			RECT r{};
			if (!GetWindowRect(child, &r) || !rectValid(r)) return TRUE;
			int depth = 0;
			for (HWND up = GetParent(child); up && up != cc->top && depth < 64; up = GetParent(up)) ++depth;
			cc->out->push_back(ChildWin{ child, r, depth });
			return TRUE;
		}, reinterpret_cast<LPARAM>(&c));
	}

	/** 光标下最深的可见子窗：只在**顶层树没给出细节点**时作为第二次下钻的起点。
	 *  浏览器自身 UI（标签栏/地址栏）挂在顶层窗口的树里，而 Chromium 的渲染子窗只覆盖
	 *  网页区域 —— 所以不能一上来就从它开始钻。 */
	HWND anchorWindowAt(WinEntry& w, POINT pt)
	{
		if (!w.childrenScanned) scanChildWindows(w);
		HWND best = w.hwnd;
		int depth = -1;
		LONGLONG area = 0;
		for (const auto& c : w.children) {
			if (!rectContainsPt(c.rect, pt)) continue;
			const LONGLONG a = rectArea(c.rect);
			if (c.depth > depth || (c.depth == depth && a < area)) {
				depth = c.depth;
				area = a;
				best = c.hwnd;
			}
		}
		return best;
	}

	// ---------------- 2) 无障碍树下钻（会话内复用） ----------------
	/** 命中链：[0] 最细节点，末尾是下钻起点窗口。 */
	using PickPath = std::vector<RECT>;

	struct DrillNode {
		IUIAutomationElement* el{ nullptr };        // 引用由 DrillTree 统一释放
		IUIAutomationElementArray* pending{ nullptr }; // 尚未解码完的子节点集合
		int pendingNext{ 0 };
		int pendingTotal{ 0 };
		RECT rect{};                                // 已裁剪到窗口范围
		int parent{ -1 };
		bool structural{ false };                   // Pane/Group：可能是纯包裹层，回溯时可穿过
		bool fetched{ false };
		bool expanded{ false };
		bool failed{ false };
		bool retried{ false };
		std::vector<int> children;                  // 兄弟顺序 = 绘制顺序
	};

	/** 一棵窗口的无障碍树。跨多次悬停保留：已展开的层不再向提供者重复索取，
	 *  后续查询只在本地矩形里走；预算没花完的层留到下一次继续。 */
	struct DrillTree {
		HWND anchor{ nullptr };
		RECT bounds{};
		ULONGLONG stamp{ 0 };
		IUIAutomation* automation{ nullptr };
		IUIAutomationCacheRequest* creq{ nullptr };
		IUIAutomation2* automation2{ nullptr };
		std::vector<DrillNode> nodes;

		void releaseNodes()
		{
			for (auto& n : nodes) {
				if (n.pending) n.pending->Release();
				if (n.el) n.el->Release();
			}
			nodes.clear();
		}
	};

	// 同样只由查询工作线程访问
	std::vector<std::unique_ptr<DrillTree>>& drillCache()
	{
		static std::vector<std::unique_ptr<DrillTree>> cache;
		return cache;
	}

	void clearDrillCaches()
	{
		auto& cache = drillCache();
		for (auto& t : cache)
			if (t) t->releaseNodes();
		cache.clear();
	}

	/** 按剩余预算给本次跨进程调用设超时（只有 IUIAutomation2 提供；拿不到就跳过）。 */
	void armTimeout(DrillTree& tree, DWORD remainingMs)
	{
		if (!tree.automation2) return;
		const DWORD ms = (std::max)((DWORD)1, (std::min)(remainingMs, (DWORD)60000));
		tree.automation2->put_ConnectionTimeout(ms);
		tree.automation2->put_TransactionTimeout(ms);
	}

	/** 是否"结构容器"（Pane/Group）—— 只有这类才允许回溯穿过。 */
	bool isStructuralKind(IUIAutomationElement* el, IUIAutomationCacheRequest* creq)
	{
		CONTROLTYPEID ct{ 0 };
		const HRESULT hr = creq ? el->get_CachedControlType(&ct) : el->get_CurrentControlType(&ct);
		if (FAILED(hr)) return false;
		return ct == UIA_PaneControlTypeId || ct == UIA_GroupControlTypeId;
	}

	/** 取（或新建）某个窗口的下钻树。窗口移动、缓存过期或槽位被挤占时整棵树重建。 */
	DrillTree* treeFor(HWND anchor, RECT bounds, IUIAutomation* automation,
		IUIAutomationCacheRequest* creq, IUIAutomation2* automation2)
	{
		if (!automation || !creq || !rectValid(bounds)) return nullptr;
		const ULONGLONG now = GetTickCount64();
		auto& cache = drillCache();

		for (auto& t : cache) {
			if (!t || t->anchor != anchor) continue;
			if (rectEqual(t->bounds, bounds) && now - t->stamp <= kTreeTtlMs) {
				t->stamp = now;
				return t.get();
			}
		}

		DrillTree* slot = nullptr;
		for (auto& t : cache) {
			if (!t || t->anchor == anchor) { slot = t.get(); break; }
		}
		if (!slot) {
			if (cache.size() >= kMaxCachedTrees) {
				size_t oldest = 0;
				for (size_t i = 1; i < cache.size(); ++i)
					if (cache[i]->stamp < cache[oldest]->stamp) oldest = i;
				cache[oldest]->releaseNodes();
				slot = cache[oldest].get();
			}
			else {
				cache.push_back(std::make_unique<DrillTree>());
				slot = cache.back().get();
			}
		}

		slot->releaseNodes();
		slot->anchor = anchor;
		slot->bounds = bounds;
		slot->automation = automation;
		slot->creq = creq;
		slot->automation2 = automation2;
		slot->stamp = now;

		IUIAutomationElement* root{ nullptr };
		armTimeout(*slot, 600);
		HRESULT hr = automation->ElementFromHandleBuildCache(anchor, creq, &root);
		if ((FAILED(hr) || !root) && hr == kUiaTimeout) {
			armTimeout(*slot, 600);
			hr = automation->ElementFromHandleBuildCache(anchor, creq, &root);
		}
		if (FAILED(hr) || !root) {
			slot->anchor = nullptr;
			slot->stamp = 0;   // 空槽排到最旧，下次优先被别的窗口占用
			return nullptr;
		}
		DrillNode rn;
		rn.el = root;
		rn.rect = bounds;
		slot->nodes.push_back(std::move(rn));
		return slot;
	}

	enum class ExpandState { Ok, Pending, Failed };

	/** 展开一层子节点。
	 *  Pending = 预算用尽或提供者暂时超时，集合留在节点里，下一次查询接着解码；
	 *  Failed  = 提供者明确拒绝，这一支不再尝试。
	  *  全程按**下标**访问 nodes：push_back 会搬移存储，任何引用都不能跨过它。 */
	ExpandState expandNode(DrillTree& tree, int index, DWORD deadline, DWORD callLimit, uint64_t seq)
	{
		if (index < 0 || index >= (int)tree.nodes.size()) return ExpandState::Failed;
		if (tree.nodes[index].expanded) return ExpandState::Ok;
		if (tree.nodes[index].failed || !tree.nodes[index].el) return ExpandState::Failed;

		if (!tree.nodes[index].fetched) {
			// 单次跨进程调用再单独限一遍：一个卡住的提供者不该把整轮预算吃光
			const LONGLONG remaining = (std::min)((LONGLONG)deadline - (LONGLONG)GetTickCount(),
				(LONGLONG)callLimit);
			if (remaining <= 1) return ExpandState::Pending;
			armTimeout(tree, (DWORD)remaining);

			IUIAutomationElement* holder{ nullptr };
			HRESULT hr{ S_OK };
			if (index == 0) {
				// 根节点建树时已经带好一层缓存
				tree.nodes[0].el->AddRef();
				holder = tree.nodes[0].el;
			}
			else {
				hr = tree.nodes[index].el->BuildUpdatedCache(tree.creq, &holder);
				// 目标进程刚被唤醒时经常先回一次超时：同一节点补一次，多半就能过
				if ((!holder || FAILED(hr)) && hr == kUiaTimeout && !tree.nodes[index].retried) {
					tree.nodes[index].retried = true;
					const LONGLONG again = (std::min)((LONGLONG)deadline - (LONGLONG)GetTickCount(),
						(LONGLONG)callLimit);
					if (again > 1) {
						armTimeout(tree, (DWORD)again);
						hr = tree.nodes[index].el->BuildUpdatedCache(tree.creq, &holder);
					}
				}
			}

			IUIAutomationElementArray* arr{ nullptr };
			if (holder) hr = holder->GetCachedChildren(&arr);
			else if (SUCCEEDED(hr)) hr = E_FAIL;
			if (holder) holder->Release();
			if (!holder || FAILED(hr)) {
				tree.nodes[index].failed = true;
				return ExpandState::Failed;
			}
			tree.nodes[index].pending = arr;   // 空集合 = 合法叶子
			tree.nodes[index].pendingNext = 0;
			tree.nodes[index].pendingTotal = 0;
			if (arr) {
				int len = 0;
				if (SUCCEEDED(arr->get_Length(&len)) && len > 0)
					tree.nodes[index].pendingTotal = len;
			}
			tree.nodes[index].fetched = true;
			tree.stamp = GetTickCount64();
		}

		IUIAutomationElementArray* arr = tree.nodes[index].pending;
		while (tree.nodes[index].pendingNext < tree.nodes[index].pendingTotal) {
			if ((LONGLONG)GetTickCount() >= (LONGLONG)deadline) return ExpandState::Pending;
			if ((tree.nodes[index].pendingNext & 0x3F) == 0
				&& g_latestQuerySeq.load(std::memory_order_relaxed) != seq)
				return ExpandState::Pending;
			if (tree.nodes.size() >= kMaxTreeNodes) break;   // 病态页面：截断，别无限长

			const int i = tree.nodes[index].pendingNext++;
			IUIAutomationElement* child{ nullptr };
			if (!arr || FAILED(arr->GetElement(i, &child)) || !child) continue;
			BOOL off = FALSE;
			const HRESULT ohr = child->get_CachedIsOffscreen(&off);
			RECT br{};
			const HRESULT bhr = child->get_CachedBoundingRectangle(&br);
			if ((SUCCEEDED(ohr) && off) || FAILED(bhr)) {
				child->Release();
				continue;
			}
			// 先裁到窗口：坐标失效的陈旧节点会在这一步被丢掉
			RECT clipped = intersectRect(br, tree.bounds);
			if (clipped.right - clipped.left < 2 || clipped.bottom - clipped.top < 2) {
				child->Release();
				continue;
			}
			DrillNode node;
			node.el = child;
			node.rect = clipped;
			node.parent = index;
			node.structural = isStructuralKind(child, tree.creq);
			const int self = (int)tree.nodes.size();
			tree.nodes.push_back(std::move(node));
			tree.nodes[index].children.push_back(self); // 重新取下标：push_back 可能已搬移
		}

		if (tree.nodes[index].pending) {
			tree.nodes[index].pending->Release();
			tree.nodes[index].pending = nullptr;
		}
		tree.nodes[index].expanded = true;
		return ExpandState::Ok;
	}

	/** 本层含点的最后一个兄弟；没有返回 -1。后出现的兄弟在绘制顺序上压在先出现的上面。 */
	int lastContainingChild(const DrillTree& tree, int index, POINT pt)
	{
		const std::vector<int>& sibs = tree.nodes[index].children;
		for (int i = (int)sibs.size() - 1; i >= 0; --i)
			if (rectContainsPt(tree.nodes[sibs[i]].rect, pt)) return sibs[i];
		return -1;
	}

	/** 走死时的回溯：只沿"与父同框的结构容器"向上退，去找更早的、同样含点的兄弟分支。
	 *  Chromium 一类框架会在内容分支之后再挂一个等尺寸的包裹层，不回退就会在第一层断掉。 */
	int earlierOverlappingBranch(const DrillTree& tree, int index, POINT pt)
	{
		int cur = index;
		while (true) {
			const int parent = tree.nodes[cur].parent;
			if (parent < 0 || !tree.nodes[cur].structural
				|| !rectEqual(tree.nodes[parent].rect, tree.nodes[cur].rect))
				return -1;
			const std::vector<int>& sibs = tree.nodes[parent].children;
			for (int i = 0; i < (int)sibs.size(); ++i) {
				const int ci = sibs[i];
				if (ci == cur) break;
				if (rectContainsPt(tree.nodes[ci].rect, pt)) return ci;
			}
			cur = parent;
		}
	}

	PickPath buildPickPath(const DrillTree& tree, int cur, POINT pt)
	{
		// 从最细节点往上收，得到的就是"最细 → 窗口"的顺序（PickPath 约定 [0] 是最细节点）。
		// 之前这里又 reverse 了一次，返回的是"窗口 → 最细"，下游把 front() 当叶子用，
		// 于是永远拿到最外层整窗矩形 —— 浏览器标签栏/地址栏这类深层控件因此一直选不中。
		PickPath path;
		for (int i = cur; i >= 0 && i < (int)tree.nodes.size(); i = tree.nodes[i].parent) {
			const RECT r = tree.nodes[i].rect;
			if (r.right - r.left < 1 || r.bottom - r.top < 1) continue;
			if (!rectContainsPt(r, pt)) continue;
			if (!path.empty() && rectEqual(path.back(), r)) continue;
			path.push_back(r);
		}
		return path;
	}

	/** 在缓存树里走到最细节点。
	 *  pending 回写"还有没展开完的层"（预算/超时/被新请求打断），停稳后可以接着钻。 */
	bool walkTree(DrillTree& tree, POINT pt, DWORD budgetMs, DWORD callLimitMs, bool refine,
		uint64_t seq, const std::function<void(const PickPath&)>& publish,
		bool& pending, PickPath& out)
	{
		pending = false;
		out.clear();
		const DWORD deadline = GetTickCount() + budgetMs;
		constexpr int kMaxSteps = 80;
		int cur = 0;
		ULONGLONG lastPublish = 0;
		for (int step = 0; step < kMaxSteps; ++step) {
			if (g_latestQuerySeq.load(std::memory_order_relaxed) != seq) {
				pending = true;
				break;
			}
			const ExpandState st = expandNode(tree, cur, deadline, callLimitMs, seq);
			if (st == ExpandState::Pending) {
				pending = true;
				break;
			}
			if (st == ExpandState::Failed) break;

			const int child = lastContainingChild(tree, cur, pt);
			if (child >= 0) {
				cur = child;
				// 细化阶段边钻边回传：用户先看到大框，再一格格收到最细节点
				if (refine && publish) {
					const ULONGLONG now = GetTickCount64();
					if (now - lastPublish >= 32) {
						lastPublish = now;
						PickPath partial = buildPickPath(tree, cur, pt);
						if (!partial.empty()) publish(partial);
					}
				}
				continue;
			}
			const int alt = earlierOverlappingBranch(tree, cur, pt);
			if (alt < 0) break;
			cur = alt;
		}
		out = buildPickPath(tree, cur, pt);
		return !out.empty();
	}

	/** MSAA 备用命中测试：同样使用提供者自身的命中测试，不依赖树遍历。现代 Chrome/Edge 为纯 UIA
	 *  provider，AccessibleObjectFromWindow(OBJID_CLIENT) 直接失败，本函数会快速返回空；
	 *  旧版 WebView、部分第三方浏览器或 Firefox 树异常时，accHitTest 可补充 UIA 的不足。 */
	RECT msaaHitAt(HWND hwnd, POINT pt)
	{
		if (!hwnd || !IsWindow(hwnd)) return RECT{ 0, 0, 0, 0 };
		IAccessible* acc{ nullptr };
		if (FAILED(AccessibleObjectFromWindow(hwnd, OBJID_CLIENT, IID_IAccessible,
			reinterpret_cast<void**>(&acc))) || !acc)
			return RECT{ 0, 0, 0, 0 };
		VARIANT self{};
		VariantInit(&self);
		self.vt = VT_I4;
		self.lVal = CHILDID_SELF;
		VARIANT hit{};
		VariantInit(&hit);
		RECT out{ 0, 0, 0, 0 };
		auto acceptRect = [&](long l, long t, long w, long h) {
			if (w <= 0 || h <= 0) return;
			const RECT r{ l, t, l + w, t + h };
			if (rectContainsPt(r, pt) && w >= 2 && h >= 2) out = r;
		};
		const HRESULT hhr = acc->accHitTest(pt.x, pt.y, &hit);
		if (SUCCEEDED(hhr) && hit.vt == VT_DISPATCH && hit.pdispVal) {
			// accHitTest 直接返回了子对象本身（VT_DISPATCH）
			IAccessible* sub{ nullptr };
			if (SUCCEEDED(hit.pdispVal->QueryInterface(IID_IAccessible,
				reinterpret_cast<void**>(&sub))) && sub) {
				long l = 0, t = 0, w = 0, h = 0;
				if (SUCCEEDED(sub->accLocation(&l, &t, &w, &h, self))) acceptRect(l, t, w, h);
				sub->Release();
			}
		}
		else if (SUCCEEDED(hhr) && hit.vt == VT_I4) {
			if (hit.lVal == CHILDID_SELF) {
				long l = 0, t = 0, w = 0, h = 0;
				if (SUCCEEDED(acc->accLocation(&l, &t, &w, &h, self))) acceptRect(l, t, w, h);
			}
			else {
				// 命中子对象 ID：先父对象带子 ID 直查，不支持再 get_accChild 换独立实例
				VARIANT cv{};
				VariantInit(&cv);
				cv.vt = VT_I4;
				cv.lVal = hit.lVal;
				long l = 0, t = 0, w = 0, h = 0;
				if (SUCCEEDED(acc->accLocation(&l, &t, &w, &h, cv))) {
					acceptRect(l, t, w, h);
				}
				else {
					IDispatch* disp{ nullptr };
					if (SUCCEEDED(acc->get_accChild(cv, &disp)) && disp) {
						IAccessible* childAcc{ nullptr };
						if (SUCCEEDED(disp->QueryInterface(IID_IAccessible,
							reinterpret_cast<void**>(&childAcc))) && childAcc) {
							long l2 = 0, t2 = 0, w2 = 0, h2 = 0;
							if (SUCCEEDED(childAcc->accLocation(&l2, &t2, &w2, &h2, self)))
								acceptRect(l2, t2, w2, h2);
							childAcc->Release();
						}
						disp->Release();
					}
				}
				VariantClear(&cv);
			}
		}
		VariantClear(&self);
		VariantClear(&hit);
		acc->Release();
		return out;
	}

	// ---------------- 4) 桌面图标 ----------------
	struct DesktopIconListCache {
		HWND list{ nullptr };
		HWND exclude{ nullptr };
		ULONGLONG stamp{ 0 };
		bool valid{ false };
	};

	DesktopIconListCache& desktopIconListCache()
	{
		static DesktopIconListCache cache;
		return cache;
	}

	void resetDesktopIconListCache()
	{
		desktopIconListCache() = DesktopIconListCache{};
	}

	/** 桌面图标宿主（SysListView32）定位：桌面层在元素查找主链里被 isDesktopOrShell 整体排除
	 *  （否则会选中壁纸/整屏），这里在 Progman / WorkerW 及其全部后代里找覆盖 pt 的可见列表窗。
	 *  结果按会话短缓存：鼠标在桌面上滑动时不必每次重扫窗口树。 */
	HWND desktopIconListViewAt(POINT pt, HWND exclude)
	{
		auto& cache = desktopIconListCache();
		const ULONGLONG now = GetTickCount64();
		if (cache.valid && cache.exclude == exclude && now - cache.stamp <= kSnapshotTtlMs) {
			if (!cache.list) return nullptr;
			if (IsWindow(cache.list)) {
				RECT r{};
				if (GetWindowRect(cache.list, &r) && rectContainsPt(r, pt)) return cache.list;
			}
		}

		struct Ctx {
			POINT pt;
			HWND exclude;
			HWND hit{ nullptr };
		} c{ pt, exclude, nullptr };

		EnumWindows([](HWND top, LPARAM lp) -> BOOL {
			auto* cc = reinterpret_cast<Ctx*>(lp);
			if (top == cc->exclude || !IsWindowVisible(top) || IsIconic(top)) return TRUE;
			wchar_t cls[256]{};
			if (GetClassNameW(top, cls, 256) <= 0) return TRUE;
			if (wcscmp(cls, L"Progman") != 0 && wcscmp(cls, L"WorkerW") != 0) return TRUE;
			RECT tr{};
			if (!GetWindowRect(top, &tr) || !rectContainsPt(tr, cc->pt)) return TRUE;
			EnumChildWindows(top, [](HWND child, LPARAM lp2) -> BOOL {
				auto* cc2 = reinterpret_cast<Ctx*>(lp2);
				if (child == cc2->exclude || !IsWindowVisible(child)) return TRUE;
				wchar_t ccls[256]{};
				if (GetClassNameW(child, ccls, 256) <= 0) return TRUE;
				if (wcscmp(ccls, L"SysListView32") != 0) return TRUE;
				RECT cr{};
				if (!GetWindowRect(child, &cr) || !rectContainsPt(cr, cc2->pt)) return TRUE;
				cc2->hit = child;
				return FALSE;
			}, reinterpret_cast<LPARAM>(cc));
			return cc->hit ? FALSE : TRUE;
		}, reinterpret_cast<LPARAM>(&c));

		cache.list = c.hit;
		cache.exclude = exclude;
		cache.stamp = now;
		cache.valid = true;
		return c.hit;
	}

	/** 一次性扫出桌面图标列表全部直接子项矩形，供上层缓存 + 本地命中。只取直接子项、不下钻到
	 *  图标位图/名称文本，命中粒度就是整个"图标 + 名称"项（与资源管理器选中态一致）。
	 *  跨进程 RPC 由 200 项 / 50ms 双上限兜住。 */
	bool scanDesktopIconItems(IUIAutomation* automation, IUIAutomationCacheRequest* creq, HWND list,
		std::vector<RECT>& outRects)
	{
		outRects.clear();
		if (!automation || !list) return false;
		IUIAutomationElement* root{ nullptr };
		if (creq) {
			if (FAILED(automation->ElementFromHandleBuildCache(list, creq, &root)) || !root) return false;
		}
		else if (FAILED(automation->ElementFromHandle(list, &root)) || !root) return false;

		auto getRect = [creq](IUIAutomationElement* el, RECT* br) -> bool {
			if (creq && SUCCEEDED(el->get_CachedBoundingRectangle(br))) return true;
			return SUCCEEDED(el->get_CurrentBoundingRectangle(br));
		};

		bool ok = false;
		RECT rr{};
		if (getRect(root, &rr)) { // 根可读即视为列表可枚举（空桌面 = 可枚举但零项）
			IUIAutomationTreeWalker* walker{ nullptr };
			if (SUCCEEDED(automation->get_ControlViewWalker(&walker)) && walker) {
				IUIAutomationElement* child{ nullptr };
				const HRESULT fhr = creq ? walker->GetFirstChildElementBuildCache(root, creq, &child)
					: walker->GetFirstChildElement(root, &child);
				if (SUCCEEDED(fhr)) {
					ok = true;
					const DWORD t0 = GetTickCount();
					int guard = 0;
					while (child && guard++ < 200) {
						if (GetTickCount() - t0 > 50u) {
							child->Release();
							child = nullptr;
							break;
						}
						RECT cr{};
						if (getRect(child, &cr) && rectValid(cr)
							&& cr.right - cr.left >= 4 && cr.bottom - cr.top >= 4)
							outRects.push_back(cr);
						IUIAutomationElement* next{ nullptr };
						if (creq) walker->GetNextSiblingElementBuildCache(child, creq, &next);
						else walker->GetNextSiblingElement(child, &next);
						child->Release();
						child = next;
					}
				}
				walker->Release();
			}
		}
		root->Release();
		return ok;
	}

	/** 图标布局在数百毫秒内基本不变：缓存后每次 hover 只做本地"含点最小项"比对，不再每次
	 *  查询都跨进程枚举上百个子项（那是桌面查找元素卡顿/阻塞感的来源）。 */
	RECT desktopIconItemRectAt(POINT pt, HWND list, IUIAutomation* automation,
		IUIAutomationCacheRequest* creq)
	{
		struct Cache {
			std::vector<RECT> rects;
			HWND list{ nullptr };
			ULONGLONG stamp{ 0 };
		};
		static Cache cache; // 只在查询线程访问，无需加锁
		constexpr ULONGLONG kIconCacheMs{ 800 };
		const ULONGLONG now = GetTickCount64();
		if (list != cache.list || now - cache.stamp > kIconCacheMs) {
			std::vector<RECT> rects;
			if (scanDesktopIconItems(automation, creq, list, rects)) {
				cache.rects.swap(rects);
				cache.list = list;
				cache.stamp = now;
			}
			else {
				cache.list = nullptr; // 列表读不到：不留旧缓存，下次查询重试
				cache.rects.clear();
			}
		}
		if (cache.list != list) return RECT{ 0, 0, 0, 0 };
		RECT best{};
		for (const RECT& r : cache.rects) {
			if (rectContainsPt(r, pt) && (!rectValid(best) || rectArea(r) < rectArea(best)))
				best = r;
		}
		return best;
	}

	// ---------------- 5) 无障碍树惰性激活：机会性脉冲 ----------------
	// 唤醒只是兼容尝试，绝不是识别成功的前提；状态跨查询保持（只在查询线程用）
	constexpr int kMaxWakeAttempts{ 5 };
	constexpr ULONGLONG kWakeCooldownMs{ 300 };
	HWND g_wakeTop{ nullptr };
	ULONGLONG g_wakeMs{ 0 };
	int g_wakeCount{ 0 };
	bool g_lastCoarse{ false };

	/** 无障碍树是惰性的：目标进程收到首个 WM_GETOBJECT 之后才异步建树（实测 Chromium/Firefox
	 *  都要数百 ms）。树没建好时下钻只能停在整块级大节点上，故本轮没拿到具体元素时补一次脉冲。
	 *  同一窗口只在"上一轮仍是粗框、冷却期满、未达次数上限"时补，连续几次仍粗框即停，等鼠标
	 *  移动/切标签/换窗口再试。 */
	void nudgeAccessibility(HWND anchor, bool prevCoarse)
	{
		const ULONGLONG now = GetTickCount64();
		const bool newTop = anchor != g_wakeTop;
		if (newTop) {
			g_wakeTop = anchor;
			g_wakeCount = 0;
		}
		if (!newTop && !(prevCoarse && now - g_wakeMs >= kWakeCooldownMs
			&& g_wakeCount < kMaxWakeAttempts))
			return;
		g_wakeCount = newTop ? 1 : g_wakeCount + 1;
		g_wakeMs = now;
		if (anchor && IsWindow(anchor)) {
			DWORD_PTR res{ 0 };
			// SMTO_ABORTIFHUNG + 120ms：目标进程卡死也只等 120ms，绝不拖住查找线程
			SendMessageTimeoutW(anchor, WM_GETOBJECT, 0, OBJID_CLIENT, SMTO_ABORTIFHUNG, 120, &res);
		}
	}

	// ---------------- 6) 主链 ----------------
	/** 命中 screen 下的元素，结果是一条命中链（out[0]=最细节点，末尾=窗口）。
	 *  coarse 回写"结果还不够细"：可能仍是整块级容器，也可能还有层没展开完
	 *  （下钻预算用尽、提供者超时），UI 侧据此在光标停稳后继续细化。
	 *  refine=false = 实时命中（鼠标还在移动，用短预算尽快给结果）；
	 *  refine=true  = 驻留细化（同一固定点，预算更长，并且边钻边回传中间结果）。 */
	bool elementAtRaw(POINT screen, HWND exclude, bool refine, uint64_t seq,
		const std::function<void(const PickPath&)>& progress, PickPath& out, bool& coarse)
	{
		out.clear();
		const bool prevCoarse = g_lastCoarse;
		g_lastCoarse = false;
		coarse = false;
		auto& ctx = uiaCtx();
		IUIAutomation* automation = ctx.automation;
		IUIAutomationCacheRequest* creq = ctx.cacheRequest;

		// 顶层窗直接从会话快照取：遮挡/可见性都已在快照里筛过，查询时不再碰窗口样式
		WinEntry* top = topWindowAt(screen, exclude);
		if (!top) {
			// 桌面图标：桌面层(Progman/WorkerW)不在候选里，这里单独定位 SysListView32。
			// 命中"图标+名称"项；空白桌面退回整屏兜底，不误报元素。
			const HWND list = automation ? desktopIconListViewAt(screen, exclude) : nullptr;
			if (list) {
				// 桌面图标也是 UIA 查询：给独立时间窗，别继承上一次下钻留下的 1ms
				if (ctx.automation2) {
					ctx.automation2->put_ConnectionTimeout(500);
					ctx.automation2->put_TransactionTimeout(500);
				}
				const RECT r = desktopIconItemRectAt(screen, list, automation, creq);
				if (rectValid(r) && rectContainsPt(r, screen)) {
					out.push_back(r);
					return true;
				}
			}
			out.push_back(monitorRectAt(screen));
			coarse = true;
			return true;
		}

		const HWND topHwnd = top->hwnd;
		const HWND anchor = anchorWindowAt(*top, screen);
		const RECT anchorBounds = hwndBoundsRect(anchor);

		if (automation && creq) {
			// 1) 先从**顶层窗口**的树走一遍：浏览器自带的 UI（标签栏、地址栏、工具栏）挂在
			//    顶层窗口的 UIA 树里。若先查"光标下最深的子窗"，Chromium 的渲染子窗只覆盖
			//    网页区域，标签栏按不到，最后会被网页容器顶掉。
			const DWORD budgetMs = refine ? 1500u : 168u;
			const DWORD callLimitMs = refine ? 500u : 168u;
			const RECT topBounds = hwndBoundsRect(topHwnd);
			PickPath drilled;
			bool drilledPending = false;
			bool drilledFiner = false;
			RECT drilledBase = topBounds;

			if (DrillTree* topTree = treeFor(topHwnd, topBounds, automation, creq, ctx.automation2)) {
				bool pending = false;
				const bool ok = walkTree(*topTree, screen, budgetMs, callLimitMs, refine, seq, progress, pending, drilled);
				drilledPending = pending;
				drilledFiner = ok && drilled.size() >= 2;
			}

			// 顶层树只给到整块、或压根没给结果时，再换"光标下的子窗"树钻一次
			//（有些框架把无障碍子树只挂在子窗上，顶层树看不到内容）。两份结果取更细的那份。
			const bool topCoarse = !drilledFiner || drilled.empty()
				|| isPageLevelRect(drilled.front(), drilledBase);
			if (topCoarse && anchor != topHwnd) {
				if (DrillTree* anchorTree = treeFor(anchor, anchorBounds, automation, creq, ctx.automation2)) {
					PickPath anchorPath;
					bool pending = false;
					const bool ok = walkTree(*anchorTree, screen, budgetMs, callLimitMs, refine, seq, progress, pending, anchorPath);
					if (pending) drilledPending = true;
					const bool anchorFiner = ok && anchorPath.size() >= 2;
					const bool better = anchorFiner && (!drilledFiner
						|| rectArea(anchorPath.front()) < rectArea(drilled.front()));
					if (better) {
						drilled = std::move(anchorPath);
						drilledFiner = true;
						drilledBase = anchorBounds;
					}
				}
			}

			const bool drilledOk = drilledFiner;

			// 2) 选叶：只用下钻得到的叶子（命中测试只查目标窗口自己的树，绝不改动遮罩的窗口样式，
			//    因此悬停查询再慢也不会影响鼠标输入）。下钻有时只停在铺满整页的容器上，这时先让
			//    MSAA 的提供者命中测试补一刀；仍没有更细节点才退回整页级容器。
			RECT leaf{};
			bool haveLeaf = false;
			auto consider = [&](const RECT& r, bool pageLevelAllowed) {
				if (!rectValid(r) || rectEqual(r, drilledBase)) return;
				const bool pageLevel = isPageLevelRect(r, drilledBase);
				if (pageLevel && !pageLevelAllowed) return;
				if (haveLeaf && pageLevel && !isPageLevelRect(leaf, drilledBase)) return;
				if (haveLeaf && rectArea(r) >= rectArea(leaf)) return;
				leaf = r;
				haveLeaf = true;
			};
			if (drilledOk && !drilled.empty()) consider(drilled.front(), false);
			if (!haveLeaf) {
				// MSAA 备用命中测试：使用提供者自身的命中测试，不依赖树遍历；失败时返回空结果且无副作用
				const RECT ma = msaaHitAt(anchor, screen);
				if (rectValid(ma) && ma.right - ma.left >= 4 && ma.bottom - ma.top >= 4) {
					leaf = ma;
					haveLeaf = true;
				}
			}
			if (!haveLeaf && drilledOk && !drilled.empty()) consider(drilled.front(), true);

			if (haveLeaf) {
				out.push_back(leaf);
				// 3) 祖先：下钻链里真正包含叶子的那些层，由内到外补齐，末尾放窗口本身
				for (const RECT& r : drilled) {
					if (rectEqual(r, out.back())) continue;
					if (!rectContainsRect(r, out.back())) continue;
					out.push_back(r);
				}
				if (rectValid(drilledBase) && !rectEqual(out.back(), drilledBase)
					&& rectContainsRect(drilledBase, out.back()))
					out.push_back(drilledBase);
				coarse = isPageLevelRect(leaf, drilledBase) || drilledPending;
				g_lastCoarse = coarse;
				return true;
			}

			// 完全取不到节点：树可能还没建好，给锚点窗补一次脉冲，下一轮再试
			nudgeAccessibility(anchor, prevCoarse);
		}

		RECT r{};
		if (!hwndBounds(anchor, r) || r.right - r.left < 4 || r.bottom - r.top < 4)
			hwndBounds(topHwnd, r);
		if (!rectValid(r)) return false;
		out.push_back(r);
		g_lastCoarse = true;
		coarse = true;
		return true;
	}

	bool elementAt(POINT screen, HWND exclude, bool refine, uint64_t seq,
		const std::function<void(const PickPath&)>& progress, PickPath& out, bool& coarse)
	{
		const bool ok = elementAtRaw(screen, exclude, refine, seq, progress, out, coarse);
		// 按"光标所在那块屏幕"裁剪：不少容器节点的布局盒远大于屏幕（实测整文档高的列容器），
		// 整框看着就像"没找到元素"。只保留屏幕上真正可见的那部分。
		const RECT mon = monitorRectAt(screen);
		for (RECT& r : out) {
			if (rectValid(r) && rectValid(mon)) r = intersectRect(r, mon);
		}
		if (!out.empty() && !rectValid(out.front())) {
			out.clear();
			return false;
		}
		return ok;
	}

	// ——— 元素查询工作线程 ———
	// 查询是跨进程调用（UIA/MSAA）。浏览器第一次被问时会现建无障碍树，实测冷启要几百毫秒 ——
	// 以前在 UI 线程上直接查，于是"头一次悬停/框选整个界面卡住，过一会儿才顺"（像要热机）。
	// 现在查询一律丢给工作线程，结果异步回 UI 线程：UI 线程从投递到应用结果全程不被阻塞。
	namespace HoverQuery
	{
		constexpr UINT kMsgResult{ WM_APP + 0x431 };
		// path[0] = 最细节点，后面依次是祖先，末尾是窗口本身
		// coarse   = 结果还不够细（整块级容器 / 还有层没展开完），UI 侧据此武装驻留细化
		// progress = 细化过程中的中间链，只用于刷新高亮，不代表查询结束
		using Sink = std::function<void(const PickPath& path, bool ok, uint64_t seq,
			bool coarse, bool progress)>;

		std::mutex g_mtx;
		std::condition_variable g_cv;
		bool g_pending{ false };
		bool g_clearRequested{ false }; // 会话结束/取消：让工作线程释放缓存的 COM 对象
		bool g_stop{ false };
		bool g_started{ false };
		POINT g_req{};
		HWND g_reqExclude{ nullptr }; // 遮罩自身 HWND：命中测试必须排除掉，否则命中"莫须有"
		bool g_reqRefine{ false };    // 驻留细化档：预算更长，钻得更深
		uint64_t g_reqSeq{ 0 };
		uint64_t g_seqSource{ 0 };
		HWND g_ui{ nullptr };
		HANDLE g_thread{ nullptr };
		// 只在 UI 线程读写（投递方与结果回调都是 UI 线程）
		Sink g_sink;

		struct Payload {
			PickPath path;
			bool ok{ false };
			bool coarse{ false };
			bool progress{ false };
			uint64_t seq{ 0 };
		};

		LRESULT CALLBACK resultProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
		{
			if (msg == kMsgResult) {
				std::unique_ptr<Payload> p{ reinterpret_cast<Payload*>(lp) };
				if (p && g_sink) g_sink(p->path, p->ok, p->seq, p->coarse, p->progress);
				return 0;
			}
			return DefWindowProcW(hwnd, msg, wp, lp);
		}

		/** 缓存代次变了就丢掉下钻树/桌面快照（只在工作线程调用，COM 引用也在本线程释放）。 */
		void dropCachesIfStale()
		{
			static uint64_t seen = 0;
			const uint64_t gen = g_cacheGeneration.load(std::memory_order_relaxed);
			if (gen == seen) return;
			seen = gen;
			clearDrillCaches();
			desktopSnapshot().valid = false;
			resetDesktopIconListCache();
		}

		void workerMain()
		{
			CoInitializeEx(nullptr, COINIT_MULTITHREADED);
			std::unique_lock lk(g_mtx);
			while (true) {
				g_cv.wait(lk, [] { return g_stop || g_pending || g_clearRequested; });
				if (g_stop) break;
				if (g_clearRequested) {
					g_clearRequested = false;
					lk.unlock();
					dropCachesIfStale();
					lk.lock();
					continue;
				}

				const POINT pt = g_req;
				const HWND exclude = g_reqExclude;
				const bool refine = g_reqRefine;
				const uint64_t seq = g_reqSeq;
				g_pending = false;   // 只做"最新那一次"：中途来的新请求直接覆盖，不排队
				HWND ui = g_ui;
				lk.unlock();

				dropCachesIfStale();

				PickPath path;
				bool coarse = false;
				// 细化阶段把中间链直接回传：大框先出现，再逐级收到最细节点
				auto publish = [ui, seq](const PickPath& p) {
					if (!ui || p.empty()) return;
					auto* payload = new Payload{ p, true, false, true, seq };
					if (!PostMessageW(ui, kMsgResult, 0, reinterpret_cast<LPARAM>(payload)))
						delete payload;
				};
				const bool ok = elementAt(pt, exclude, refine, seq, publish, path, coarse);

				lk.lock();
				if (g_stop || !ui) continue;
				auto* payload = new Payload{ std::move(path), ok, coarse, false, seq };
				if (!PostMessageW(ui, kMsgResult, 0, reinterpret_cast<LPARAM>(payload))) delete payload;
			}
			lk.unlock();
			// thread_local 的 UIA 实例故意不释放：线程退到进程尾部时释放，反而容易与 COM 关闭顺序冲突
			CoUninitialize();
		}

		void ensureStarted()
		{
			if (g_started) return;
			g_started = true;
			static bool registered = false;
			if (!registered) {
				WNDCLASSEXW wc{ sizeof(wc) };
				wc.lpfnWndProc = resultProc;
				wc.hInstance = GetModuleHandleW(nullptr);
				wc.lpszClassName = L"SnowAirHoverQuery";
				registered = RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
			}
			if (registered) {
				// 结果回传用的隐藏窗口必须建在 UI 线程上（此处就是）
				g_ui = CreateWindowExW(0, L"SnowAirHoverQuery", L"", 0, 0, 0, 0, 0,
					HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
			}
			g_thread = CreateThread(nullptr, 0,
				[](LPVOID) -> DWORD { workerMain(); return 0; }, nullptr, 0, nullptr);
		}

		void setSink(Sink sink) { g_sink = std::move(sink); }

		uint64_t request(POINT screen, HWND exclude, bool refine)
		{
			ensureStarted();
			uint64_t seq = 0;
			{
				std::lock_guard lk(g_mtx);
				g_req = screen;
				g_reqExclude = exclude;
				g_reqRefine = refine;
				seq = ++g_seqSource;
				g_reqSeq = seq;
				g_pending = true;
				// 正在跑的那一趟看到序号变了就会尽快收手，把线程让给这次新请求
				g_latestQuerySeq.store(seq, std::memory_order_relaxed);
			}
			g_cv.notify_one();
			return seq;
		}

		/** 作废在途查询：把序号推到比任何已投递请求都新的值，之后到达的旧结果由调用方按序号丢弃。 */
		uint64_t cancelPending()
		{
			std::lock_guard lk(g_mtx);
			g_pending = false;
			const uint64_t seq = ++g_seqSource;
			g_latestQuerySeq.store(seq, std::memory_order_relaxed);
			return seq;
		}

		/** 会话结束/取消：丢掉缓存的窗口快照与下钻树（元素引用必须在工作线程里释放）。 */
		void invalidateCache()
		{
			g_cacheGeneration.fetch_add(1, std::memory_order_relaxed);
			if (!g_started) return;
			{
				std::lock_guard lk(g_mtx);
				g_pending = false;
				g_clearRequested = true;
				g_latestQuerySeq.store(++g_seqSource, std::memory_order_relaxed);
			}
			g_cv.notify_one();
		}
	}

	bool ptIn(const D2D1_RECT_F& r, float x, float y)
	{
		return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
	}

	float clampRadiusToRect(float radius, float w, float h)
	{
		if (radius <= 0.f) return 0.f;
		return std::min(radius, std::min(w, h) * 0.5f);
	}
}

CutMask::CutMask(Ling::WinBase* win) :win{ win }
{
	loadSelectionStyle();
	// 会话开始：清掉上一会话留下的窗口快照/下钻树
	HoverQuery::invalidateCache();
	// 查询线程的结果回到 UI 线程后在这里落地：序号比当前投递旧的结果直接丢（光标早已经移开）
	HoverQuery::setSink([this](const PickPath& path, bool ok, uint64_t seq, bool coarse, bool progress) {
		if (!this->win || seq != hoverSeq_) return;
		// 锁定期内忽略旧查询结果，避免层级被改回去
		if (hoverLock_) return;
		// 细化过程中的中间链：只刷新高亮，不结束查询，也不改写细化状态
		if (progress) {
			if (hoverLevel_ > 0) return;   // 已滚轮放大时，细化结果不回落最细层级
			if (!ok || path.empty()) return;
			hoverPath_.clear();
			hoverPath_.reserve(path.size());
			for (const RECT& r : path)
				hoverPath_.push_back(clientRectFromScreen(r, this->win));
			const D2D1_RECT_F next = hoverPath_.front();
			if (!(next.right > next.left)) return;
			// 只接受更小的框：细化链是逐级收窄的，ancestor 级别的大框不该把高亮放回去
			const float nextArea = (next.right - next.left) * (next.bottom - next.top);
			const float curArea = (hoverTarget_.right - hoverTarget_.left) * (hoverTarget_.bottom - hoverTarget_.top);
			if (curArea > 0.f && nextArea >= curArea) return;
			setHoverTarget(next, true);
			return;
		}
		// 结果回来 = 这一轮查询结束；过期请求被"只做最新一次"合并丢弃时没有结果回来，
		// 也不影响输入（查询全程不碰遮罩的窗口样式与鼠标捕获）。
		hoverCoarse_ = coarse;
		hoverPath_.clear();
		if (ok) {
			hoverPath_.reserve(path.size());
			for (const RECT& r : path)
				hoverPath_.push_back(clientRectFromScreen(r, this->win));
		}
		if (hoverLevel_ < 0) hoverLevel_ = 0;
		if (!hoverPath_.empty() && hoverLevel_ >= (int)hoverPath_.size())
			hoverLevel_ = (int)hoverPath_.size() - 1;
		const D2D1_RECT_F next = hoverPath_.empty() ? D2D1::RectF() : hoverPath_[hoverLevel_];
		// 只把亚像素差异当作"没变"。以前还容忍 1~2px，结果细化出来的更小元素被当成抖动丢掉，
		// 光标下明明已经换成相邻的小元素，框却停在旧位置，单击确认时就差那 1~2px。
		if (!rectEq(hoverTarget_, next)) setHoverTarget(next, true);
		if (coarse) scheduleHoverRefine();
		else stopHoverRefine();
	});
	strokeWidth = 2.f * selectionDpi();
	paddingTop *= selectionDpi();
	paddingMargin *= selectionDpi();
	auto d2d = Ling::D2D::get();
	// 遮罩可能先于工具栏创建：先把已保存的主题色刷进运行时色板，避免第一张截图用默认绿
	ToolbarTheme::refresh();
	d2d->deviceContext->CreateSolidColorBrush(Ling::Color(ToolbarTheme::infoText).getD2DColor(), brushText.GetAddressOf());
	d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(0x000000, 0.46f), brushBg.GetAddressOf());
	d2d->deviceContext->CreateSolidColorBrush(Ling::Color(ToolbarTheme::infoBg).getD2DColor(), brushInfoBg.GetAddressOf());
	// 选区边框用主题里的「框选」色槽，跟着自定义主题走
	d2d->deviceContext->CreateSolidColorBrush(Ling::Color(ToolbarTheme::selection).getD2DColor(), brushBorder.GetAddressOf());
	d2d->deviceContext->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), brushHandleFill.GetAddressOf());
	d2d->deviceContext->CreateSolidColorBrush(Ling::Color(ToolbarTheme::infoIconMuted).getD2DColor(), brushIcon.GetAddressOf());
	d2d->deviceContext->CreateSolidColorBrush(Ling::Color(ToolbarTheme::sliderTrack).getD2DColor(), brushSliderTrack.GetAddressOf());
	d2d->deviceContext->CreateSolidColorBrush(Ling::Color(ToolbarTheme::sliderFill).getD2DColor(), brushSliderFill.GetAddressOf());
	d2d->deviceContext->CreateSolidColorBrush(Ling::Color(ToolbarTheme::sliderThumb).getD2DColor(), brushSliderThumb.GetAddressOf());
}

CutMask::~CutMask()
{
	// 先撤掉查询留下的状态（在途结果作废 / 驻留重查），再摘回填：
	// 工作线程可能还有一趟结果在路上（那个回调捕获了 this）
	cancelHoverQuery();
	HoverQuery::setSink(nullptr);
}

bool CutMask::rectEq(const D2D1_RECT_F& a, const D2D1_RECT_F& b, float eps)
{
	return std::fabs(a.left - b.left) < eps && std::fabs(a.top - b.top) < eps
		&& std::fabs(a.right - b.right) < eps && std::fabs(a.bottom - b.bottom) < eps;
}

bool CutMask::rectContains(const D2D1_RECT_F& r, POINT pos)
{
	return pos.x >= r.left && pos.x < r.right && pos.y >= r.top && pos.y < r.bottom;
}

void CutMask::clearHoverAnim()
{
	hoverAnimating_ = false;
	if (win) win->killTimer(hoverAnimTimerId);
}

void CutMask::snapHoverTarget()
{
	clearHoverAnim();
	hoverLock_ = false;
	if (hoverTarget_.right <= hoverTarget_.left || hoverTarget_.bottom <= hoverTarget_.top) return;
	// 确认时把命中框对齐到整像素：命中框来自屏幕坐标换算，可能带小数；截图是按整像素裁的，
	// 不先对齐就会出现"框的一边比实际截到的大/小半个像素"的观感偏差。
	maskRect = D2D1::RectF(std::floor(hoverTarget_.left), std::floor(hoverTarget_.top),
		std::ceil(hoverTarget_.right), std::ceil(hoverTarget_.bottom));
	hoverTarget_ = maskRect;
}

void CutMask::setHoverTarget(const D2D1_RECT_F& target, bool animate)
{
	hoverTarget_ = target;
	const float tw = target.right - target.left;
	const float th = target.bottom - target.top;
	if (tw < 2.f || th < 2.f) {
		clearHoverAnim();
		maskRect = {};
		makeLayout();
		win->refresh();
		return;
	}
	const float vw = maskRect.right - maskRect.left;
	// 首次出现：直接贴合，避免从 0 放大
	if (!animate || vw < 1.f) {
		clearHoverAnim();
		maskRect = target;
		makeLayout();
		win->refresh();
		return;
	}
	if (rectEq(maskRect, target, 0.35f)) {
		maskRect = target;
		clearHoverAnim();
		return;
	}
	// 只更新目标，显示矩形继续追赶 —— 不重开 from→to，避免 Out 缓动起步发冲
	hoverAnimating_ = true;
	win->setTimer(hoverTickMs, hoverAnimTimerId);
}

bool CutMask::wheelHover(int dir)
{
	if (!hoverPicking_ || hoverPath_.size() < 2) return false;
	int level = hoverLevel_;
	if (level < 0) level = 0;
	if (level >= (int)hoverPath_.size()) level = (int)hoverPath_.size() - 1;
	const int next = std::max(0, std::min((int)hoverPath_.size() - 1, level + (dir > 0 ? 1 : -1)));
	if (next == level) return false;
	hoverLevel_ = next;
	// 放大时锁定刚离开的较细元素，缩小时锁定新选中的较细元素
	hoverLockRect_ = hoverPath_[dir > 0 ? level : next];
	hoverLock_ = true;
	stopHoverRefine();
	// 沿用普通悬停的补间，避免切换时框跳变
	setHoverTarget(hoverPath_[next], true);
	return true;
}

void CutMask::onHoverAnimTick(UINT timerId)
{
	if (timerId != hoverAnimTimerId) return;
	if (!hoverAnimating_) {
		if (win) win->killTimer(hoverAnimTimerId);
		return;
	}
	const float dt = (float)hoverTickMs / 1000.f;
	const float a = 1.f - std::exp(-hoverChaseRate * dt);
	auto chase = [a](float& v, float to) { v += (to - v) * a; };
	chase(maskRect.left, hoverTarget_.left);
	chase(maskRect.top, hoverTarget_.top);
	chase(maskRect.right, hoverTarget_.right);
	chase(maskRect.bottom, hoverTarget_.bottom);
	if (rectEq(maskRect, hoverTarget_, 0.4f)) {
		maskRect = hoverTarget_;
		clearHoverAnim();
	}
	makeLayout();
	win->refresh();
}

bool CutMask::highlight(POINT pos, bool force)
{
	hoverPicking_ = true;
	// 锁定元素内移动不重查，避免轻微抖动冲掉放大/缩小结果
	if (hoverLock_) {
		if (rectContains(hoverLockRect_, pos)) return false;
		hoverLock_ = false;
		stopHoverRefine();
	}
	const ULONGLONG now = GetTickCount64();
	const int moved = std::abs(pos.x - lastHoverQueryPos_.x) + std::abs(pos.y - lastHoverQueryPos_.y);
	// 查询已经全部交给工作线程，界面这边只控制投递节奏：
	//  · 不管鼠标多快都有硬下限，避免把请求都堆在同一帧里；
	//  · 光标还在当前高亮框里时，多数时候只是在找更细的子节点，间隔可以放宽，
	//    但位移明显时仍然立刻重查（否则在小元素上来回移动会显得粘滞）。
	constexpr ULONGLONG kMinIntervalMs{ 24 };
	constexpr ULONGLONG kInsideIntervalMs{ 50 };
	constexpr int kInsideMinMovePx{ 10 };
	if (!force) {
		if (lastHoverQueryMs_ > 0 && now - lastHoverQueryMs_ < kMinIntervalMs)
			return false;
		const bool inside = hoverTarget_.right > hoverTarget_.left && rectContains(hoverTarget_, pos);
		if (inside && lastHoverQueryMs_ > 0 && now - lastHoverQueryMs_ < kInsideIntervalMs
			&& moved < kInsideMinMovePx)
			return false;
	}

	// 元素查询丢给工作线程（第一次问浏览器可能要几百毫秒，见 HoverQuery 的说明）。
	// 这里只记下"最新一次问的是哪儿"，结果回来时按序号判断是否还有效。
	// 查询全程不碰遮罩的窗口样式与鼠标捕获 —— 再慢也不会影响按下/拖框。
	lastHoverQueryMs_ = now;
	lastHoverQueryPos_ = pos;
	hoverLevel_ = 0;         // 新位置从最细元素重新开始
	hoverRefineTries_ = 0;   // 用户再次移动鼠标：重置驻留细化预算
	stopHoverRefine();       // 新的实时命中投出，原驻留细化定时器作废
	hoverSeq_ = HoverQuery::request(POINT{ pos.x + win->x, pos.y + win->y }, win->hwnd, false);
	return true;
}

void CutMask::cancelHoverQuery()
{
	hoverPicking_ = false;
	hoverLevel_ = 0;
	hoverLock_ = false;
	stopHoverRefine();
	hoverCoarse_ = false;
	hoverRefineTries_ = 0;
	// 在途结果全部作废：按下之后 hover 高亮不该再来改矩形（会跟拖框写的 maskRect 打架）
	hoverSeq_ = HoverQuery::cancelPending();
	// 悬停阶段结束：缓存里的无障碍元素也一并交还工作线程释放
	HoverQuery::invalidateCache();
}

void CutMask::scheduleHoverRefine()
{
	if (hoverLock_) return;   // 锁定期内不做驻留细化
	// 驻留细化预算：连续 5 次（每次 80ms + 一次细化查询）仍不够细就停，
	// 避免"页面本就无更细节点"时持续空转；鼠标一动就重置预算。
	if (hoverRefineTries_ >= 5 || hoverRefineTimerOn_) return;
	if (!(hoverTarget_.right > hoverTarget_.left) || !rectContains(hoverTarget_, lastHoverQueryPos_))
		return; // 光标已不在当前粗框内：以新请求为准，别对陈旧位置空转
	++hoverRefineTries_;
	hoverRefineTimerOn_ = true;
	win->setTimer(kHoverRefineMs, hoverRefineTimerId);
}

void CutMask::stopHoverRefine()
{
	if (!hoverRefineTimerOn_) return;
	hoverRefineTimerOn_ = false;
	if (win) win->killTimer(hoverRefineTimerId);
}

void CutMask::onHoverDwellTimer(UINT timerId)
{
	if (timerId != hoverRefineTimerId) return;
	stopHoverRefine();
	if (hoverLock_) return;
	if (!win || !win->hwnd || !hoverCoarse_) return;
	if (!(hoverTarget_.right > hoverTarget_.left) || !rectContains(hoverTarget_, lastHoverQueryPos_))
		return;
	// 鼠标仍在动（离上次查询点超 6px）：本轮驻留期作废 —— 细化是重树遍历，只该发生在
	// 同一点真正停稳之后，移动中的细化会被"只做最新一次"直接丢掉
	POINT cur{};
	if (!GetCursorPos(&cur)) return;
	ScreenToClient(win->hwnd, &cur);
	if (std::abs(cur.x - lastHoverQueryPos_.x) > 6 || std::abs(cur.y - lastHoverQueryPos_.y) > 6)
		return;
	hoverSeq_ = HoverQuery::request(POINT{ lastHoverQueryPos_.x + win->x, lastHoverQueryPos_.y + win->y },
		win->hwnd, true);
}

float CutMask::selectionDpi() const
{
	if (!win) return 1.f;
	// 没有选区时沿用宿主 dpi：与旧行为一致，也避免拿空矩形去猜显示器。
	if (maskRect.right <= maskRect.left || maskRect.bottom <= maskRect.top)
		return win->dpi;
	const RECT scr{
		(LONG)std::lround((float)win->x + maskRect.left),
		(LONG)std::lround((float)win->y + maskRect.top),
		(LONG)std::lround((float)win->x + maskRect.right),
		(LONG)std::lround((float)win->y + maskRect.bottom)
	};
	if (dpiSelValid_
		&& scr.left == dpiSelScreenRect_.left && scr.top == dpiSelScreenRect_.top
		&& scr.right == dpiSelScreenRect_.right && scr.bottom == dpiSelScreenRect_.bottom)
		return dpiSel_;
	dpiSelScreenRect_ = scr;
	dpiSel_ = DpiUtil::dpiForRect(scr);
	dpiSelValid_ = true;
	return dpiSel_;
}

ComPtr<IDWriteTextLayout> CutMask::makeIconLayout(const wchar_t* code, float slot)
{
	ComPtr<IDWriteTextLayout> out;
	auto d2d = Ling::D2D::get();
	// 必须用绑了 customFontCollection 的 format；baseTextFormat 再 SetFontFamilyName 找不到图标字
	auto* format = d2d->getTextFormat(Icon::Family);
	d2d->dwriteFactory->CreateTextLayout(code, 1, format, slot, slot, out.GetAddressOf());
	if (out) {
		out->SetFontSize(Icon::SizeSm * selectionDpi(), { 0, 1 });
		out->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
		out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
	}
	return out;
}

void CutMask::setInfoBarAvoidRects(std::vector<D2D1_RECT_F> rects)
{
	auto same = [](const D2D1_RECT_F& a, const D2D1_RECT_F& b) {
		return std::fabs(a.left - b.left) < 0.05f && std::fabs(a.top - b.top) < 0.05f
			&& std::fabs(a.right - b.right) < 0.05f && std::fabs(a.bottom - b.bottom) < 0.05f;
	};
	bool unchanged = rects.size() == infoBarAvoidRects_.size();
	for (size_t i = 0; unchanged && i < rects.size(); ++i)
		unchanged = same(rects[i], infoBarAvoidRects_[i]);
	if (unchanged) return;
	infoBarAvoidRects_ = std::move(rects);
	makeLayout();
}

void CutMask::makeLayout()
{
	const float dpiSel = selectionDpi();
	// 选区换到另一块屏：所有按 dpi 建过的文本/图标 layout 都要作废重建。
	if (std::fabs(dpiSel - labelDpi_) > 0.01f) {
		labelDpi_ = dpiSel;
		layoutPos.Reset();
		layoutSize.Reset();
		radiusValueLayout.Reset();
		lockLayout.Reset();
		unlockLayout.Reset();
		radiusLayout.Reset();
		shadowLayout.Reset();
		labelIx_ = labelIy_ = labelIw_ = labelIh_ = -1;
	}
	// 边框 / 内缩也按选区所在屏实时重算（paintBorder 还会再兜一次）。
	strokeWidth = 2.f * dpiSel;
	paddingTop = 2.f * dpiSel;
	paddingMargin = 3.f * dpiSel;
	// 追赶动画中：尺寸文案用逻辑目标，避免 W×H 每帧跳变把信息栏撑抖。
	// 其余时候必须读 maskRect —— hoverTarget_ 只是"上一次命中的元素框"，点选确认后
	// 它会被 snapHoverTarget() 固定下来不再跟随；若一直优先取它，进入调整阶段后拖边
	// 只改 maskRect，左上角的 X/Y 和尺寸就会停在元素原位不动（曾经就是这个表现）。
	const D2D1_RECT_F& labelR = hoverAnimating_ ? hoverTarget_ : maskRect;
	const int ix = (int)std::lround(labelR.left);
	const int iy = (int)std::lround(labelR.top);
	const int iw = (int)std::lround(labelR.right - labelR.left);
	const int ih = (int)std::lround(labelR.bottom - labelR.top);
	const float gap = strokeWidth + 2.f * selectionDpi();
	const float barH = ToolbarTheme::infoHeight * selectionDpi();
	const float padX = ToolbarTheme::infoPadX * selectionDpi();
	const float iconSlot = ToolbarTheme::infoIconSlot * selectionDpi();
	const float iconGap = ToolbarTheme::infoIconGap * selectionDpi();
	const float sliderW = ToolbarTheme::sliderWidth * selectionDpi();
	const float valueW = ToolbarTheme::sliderValueWidth * selectionDpi();
	const float valueGap = ToolbarTheme::sliderValueGap * selectionDpi(); // 与 PropSlider 滑条↔数值间距一致
	const float splitGap = ToolbarTheme::infoSplitterGap * selectionDpi();
	const float swatch = swatchSize * selectionDpi();
	// 色块与所有信息栏图标共用同一间距规则：前一个控件占满槽位后隔 infoSwatchGap。
	const float swatchGap = ToolbarTheme::infoSwatchGap * selectionDpi();
	const bool showRadiusSlider = selRadius_ > 0.f;
	const bool showSwatch = selShadowW_ > 0;

	auto placeBar = [&](float posW, float sizeW) {
		// X Y | 锁 | W×H px | 分隔 | 圆角 [滑条+数值] | 阴影 [色块]
		float content = posW + iconGap + iconSlot + iconGap + sizeW;
		content += splitGap + 1.f * selectionDpi() + splitGap;
		content += iconSlot;
		if (showRadiusSlider) content += iconGap + sliderW + valueGap + valueW;
		content += iconGap + iconSlot;
		if (showSwatch) content += swatchGap + swatch;
		const float barW = padX + content + padX;
		// 信息栏默认放在选区/命中元素上方；贴边时依次尝试下方、右侧、左侧，
		// 同时避开主工具栏/属性栏（infoBarAvoidRects_ 由宿主在布局工具窗后回灌）。
		// 四边都没有空位（全屏选区等）才退回框内，并尽量躲开工具栏。
		layoutRect = InfoBarPlacement::resolve(
			D2D1::RectF(0.f, 0.f, (float)win->w, (float)win->h), maskRect,
			barW, barH, gap, hoverPicking_, paddingMargin, infoBarAvoidRects_);
		float x = layoutRect.left + padX + posW + iconGap;
		const float y = layoutRect.top + (barH - iconSlot) * 0.5f;
		lockBtnRect = D2D1::RectF(x, y, x + iconSlot, y + iconSlot);
		x = lockBtnRect.right + iconGap;
		sizeTextX_ = x;
		x += sizeW + splitGap;
		const float splitH = 16.f * selectionDpi();
		splitterRect = D2D1::RectF(x, layoutRect.top + (barH - splitH) * 0.5f, x + 1.f * selectionDpi(), layoutRect.top + (barH + splitH) * 0.5f);
		x = splitterRect.right + splitGap;
		radiusBtnRect = D2D1::RectF(x, y, x + iconSlot, y + iconSlot);
		x = radiusBtnRect.right + iconGap;
		if (showRadiusSlider) {
			radiusSliderRect = D2D1::RectF(x, layoutRect.top, x + sliderW, layoutRect.bottom);
			x = radiusSliderRect.right + valueGap;
			radiusValueRect = D2D1::RectF(x, layoutRect.top, x + valueW, layoutRect.bottom);
			x = radiusValueRect.right + iconGap;
		}
		else {
			radiusSliderRect = {};
			radiusValueRect = {};
		}
		shadowBtnRect = D2D1::RectF(x, y, x + iconSlot, y + iconSlot);
		x = shadowBtnRect.right;
		if (showSwatch) {
			x += swatchGap;
			const float sy = layoutRect.top + (barH - swatch) * 0.5f;
			shadowSwatchRect = D2D1::RectF(x, sy, x + swatch, sy + swatch);
		}
		else {
			shadowSwatchRect = {};
		}
	};

	if (layoutPos && layoutSize && ix == labelIx_ && iy == labelIy_ && iw == labelIw_ && ih == labelIh_) {
		DWRITE_TEXT_METRICS pm{}, sm{};
		layoutPos->GetMetrics(&pm);
		layoutSize->GetMetrics(&sm);
		placeBar(pm.width, sm.width);
		rebuildRadiusValueLayout();
		return;
	}
	labelIx_ = ix; labelIy_ = iy; labelIw_ = iw; labelIh_ = ih;
	layoutPos.Reset();
	layoutSize.Reset();
	auto d2d = Ling::D2D::get();
	layoutPos = d2d->makeTextLayout(wfmt(L"X:%d  Y:%d", (int)ix, (int)iy), ToolbarTheme::infoFontSize * selectionDpi());
	layoutSize = d2d->makeTextLayout(wfmt(L"%d×%d px", (int)iw, (int)ih), ToolbarTheme::infoFontSize * selectionDpi());
	if (!layoutPos || !layoutSize) return;
	DWRITE_TEXT_METRICS pm{}, sm{};
	layoutPos->GetMetrics(&pm);
	layoutSize->GetMetrics(&sm);
	placeBar(pm.width, sm.width);
	layoutPos->SetMaxWidth(pm.width + 2.f);
	layoutPos->SetMaxHeight(barH);
	layoutSize->SetMaxWidth(sm.width + 2.f);
	layoutSize->SetMaxHeight(barH);
	rebuildRadiusValueLayout();

	if (!lockLayout) lockLayout = makeIconLayout(Icon::UnlockAspect, iconSlot);
	if (!unlockLayout) unlockLayout = makeIconLayout(Icon::UnlockAspect, iconSlot);
	if (!radiusLayout) radiusLayout = makeIconLayout(Icon::RoundCorner, iconSlot);
	if (!shadowLayout) shadowLayout = makeIconLayout(Icon::Shadow, iconSlot);
}

void CutMask::applyAspectLock(D2D1_RECT_F& r) const
{
	if (lockRatio_ <= 0.f) return;
	const bool moveLeft = adjustHit == MaskHit::Left || adjustHit == MaskHit::TopLeft || adjustHit == MaskHit::BottomLeft;
	const bool moveTop = adjustHit == MaskHit::Top || adjustHit == MaskHit::TopLeft || adjustHit == MaskHit::TopRight;
	const bool moveRight = adjustHit == MaskHit::Right || adjustHit == MaskHit::TopRight || adjustHit == MaskHit::BottomRight;
	const bool moveBottom = adjustHit == MaskHit::Bottom || adjustHit == MaskHit::BottomLeft || adjustHit == MaskHit::BottomRight;
	float w = std::max(minSize, r.right - r.left);
	float h = std::max(minSize, r.bottom - r.top);
	const bool verticalOnly = (moveTop || moveBottom) && !moveLeft && !moveRight;
	if (verticalOnly) {
		h = std::max(minSize, h);
		w = std::max(minSize, h / lockRatio_);
	}
	else {
		w = std::max(minSize, w);
		h = std::max(minSize, w * lockRatio_);
	}
	if (moveLeft && !moveRight) r.left = r.right - w;
	else r.right = r.left + w;
	if (moveTop && !moveBottom) r.top = r.bottom - h;
	else r.bottom = r.top + h;
	if (r.left < 0.f) { r.right -= r.left; r.left = 0.f; }
	if (r.top < 0.f) { r.bottom -= r.top; r.top = 0.f; }
	if (r.right > win->w) { const float d = r.right - win->w; r.right -= d; r.left -= d; }
	if (r.bottom > win->h) { const float d = r.bottom - win->h; r.bottom -= d; r.top -= d; }
	if (r.left < 0.f) r.left = 0.f;
	if (r.top < 0.f) r.top = 0.f;
}

void CutMask::toggleAspectLock()
{
	if (lockRatio_ > 0.f) lockRatio_ = 0.f;
	else {
		const float w = std::max(1.f, maskRect.right - maskRect.left);
		const float h = std::max(1.f, maskRect.bottom - maskRect.top);
		lockRatio_ = h / w;
	}
	win->refresh();
}

void CutMask::toggleSelRadius()
{
	if (selRadius_ > 0.f) {
		lastSelRadius_ = effectiveSelRadius();
		selRadius_ = 0.f;
	}
	else {
		// 上次的半径可能大于当前小选区能容纳的最大值，启用时先夹回可用范围。
		selRadius_ = std::min(lastSelRadius_ > 0.f ? lastSelRadius_ : 20.f, maxSelRadius());
		if (selRadius_ <= 0.f) selRadius_ = maxSelRadius();
	}
	saveSelectionStyle();
	makeLayout();
	win->refresh();
}

void CutMask::toggleSelShadow()
{
	if (selShadowW_ > 0) {
		lastSelShadowW_ = selShadowW_;
		selShadowW_ = 0;
	}
	else {
		selShadowW_ = lastSelShadowW_ > 0 ? lastSelShadowW_ : 10;
	}
	saveSelectionStyle();
	makeLayout();
	win->refresh();
}

float CutMask::maxSelRadius() const
{
	if (!hasRect()) return 1.f;
	const float w = std::max(1.f, maskRect.right - maskRect.left);
	const float h = std::max(1.f, maskRect.bottom - maskRect.top);
	// 圆角化后相邻两角不能重叠：最大物理半径 = 短边 / 2。
	// 滑条/记忆值都是逻辑值，所以再按选区实际 DPI 反算；至少保留 1 可供开关启用，
	// 真正绘制时 effectiveRadiusPx 仍会按物理短边夹紧。
	// 保留小数：例如 150% 下 224px 短边最大物理半径 112px，换算为逻辑值约 74.67，
	// 滑条拉到最右能正好用满 112px，而不是因取整少 1px。
	return std::max(1.f, DpiUtil::fromPx(std::min(w, h) * 0.5f, selectionDpi()));
}

float CutMask::effectiveSelRadius() const
{
	if (!hasRect() || selRadius_ <= 0.f) return 0.f;
	return std::min(selRadius_, maxSelRadius());
}

float CutMask::effectiveRadiusPx(float w, float h) const
{
	return clampRadiusToRect(effectiveSelRadius() * selectionDpi(), w, h);
}

void CutMask::rebuildRadiusValueLayout()
{
	radiusValueLayout.Reset();
	if (selRadius_ <= 0.f) return;
	auto d2d = Ling::D2D::get();
	radiusValueLayout = d2d->makeTextLayout(
		wfmt(L"%d", static_cast<int>(std::round(effectiveSelRadius()))),
		ToolbarTheme::infoFontSize * selectionDpi());
	if (!radiusValueLayout) return;
	DWRITE_TEXT_METRICS tm{};
	radiusValueLayout->GetMetrics(&tm);
	radiusValueLayout->SetMaxWidth(ToolbarTheme::sliderValueWidth * selectionDpi());
	radiusValueLayout->SetMaxHeight(ToolbarTheme::infoHeight * selectionDpi());
	radiusValueLayout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
	radiusValueLayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

void CutMask::setRadiusFromSliderX(float x)
{
	if (radiusSliderRect.right <= radiusSliderRect.left) return;
	// 与 Ling::Slider::posToValue 同一套：两端各留 thumbR
	const float r = sliderThumbR * selectionDpi();
	const float len = (radiusSliderRect.right - radiusSliderRect.left) - 2.f * r;
	if (len <= 0.f) return;
	const float t = std::clamp((x - (radiusSliderRect.left + r)) / len, 0.f, 1.f);
	const float maxRadius = maxSelRadius();
	selRadius_ = maxRadius <= 1.f ? maxRadius : 1.f + t * (maxRadius - 1.f);
	lastSelRadius_ = selRadius_;
	rebuildRadiusValueLayout();
	win->refresh();
}

void CutMask::pickShadowColor()
{
	auto* cap = castAs<WinCap>(win);
	if (!cap) return;
	// toolSub 是懒创建的：未选过标注工具时也要能打开投影取色面板
	cap->ensureHistory();
	if (!cap->toolSub) return;
	// 再点同一色块 = 收起；投影色板与标注工具共用同一个自绘取色窗。
	if (cap->toolSub->externalColorPanelOpen()) {
		cap->toolSub->closeExternalColorPanel();
		return;
	}
	if (shadowSwatchRect.right <= shadowSwatchRect.left || layoutRect.right <= layoutRect.left) return;
	const Ling::Color cur(selShadowColor_);
	ToolColorPanel::ExternalRequest req;
	req.rgba = selShadowColor_;
	req.percent = std::clamp((int)std::lround(cur.a * 100.f / 255.f), 10, 100);
	req.minPercent = 10;
	req.maxPercent = 100;
	req.anchorCenterX = (float)win->x + (shadowSwatchRect.left + shadowSwatchRect.right) * 0.5f;
	req.refTop = (float)win->y + layoutRect.top;
	req.refBottom = (float)win->y + layoutRect.bottom;
	req.preferBelow = true;
	const RECT swatchScreen{
		(LONG)std::lround(win->x + shadowSwatchRect.left), (LONG)std::lround(win->y + shadowSwatchRect.top),
		(LONG)std::lround(win->x + shadowSwatchRect.right), (LONG)std::lround(win->y + shadowSwatchRect.bottom)
	};
	req.clickInsideBars = [swatchScreen](POINT pt) { return PtInRect(&swatchScreen, pt) != FALSE; };
	req.onApply = [this](uint32_t rgba, int) {
		selShadowColor_ = rgba;   // 取色窗回的已是 Ling::Color 的 RRGGBBAA
		if (win) win->refresh();
	};
	req.onDismiss = [this]() {
		saveSelectionStyle();
		if (win) win->refresh();
	};
	const RECT parentScreen{
		(LONG)std::lround((float)win->x + layoutRect.left), (LONG)std::lround((float)win->y + layoutRect.top),
		(LONG)std::lround((float)win->x + layoutRect.right), (LONG)std::lround((float)win->y + layoutRect.bottom)
	};
	cap->toolSub->openExternalColorPanel(std::move(req), ToolbarChrome::workAreaNear(parentScreen));
}

void CutMask::loadSelectionStyle()
{
	selRadius_ = 0.f;
	lastSelRadius_ = 20.f;
	selShadowW_ = 0;
	lastSelShadowW_ = 10;
	selShadowColor_ = 0x00000040u;
	if (!rememberSelectionStyle()) return;
	auto* s = Setting::get();
	if (!s) return;
	const int radius = s->getToolLastInt(kSelStyleTool, kSelRadiusKey, -1);
	// 不按固定 256 截断历史值：实际上限取决于当前选区，由 effectiveSelRadius 动态夹紧。
	if (radius >= 0) selRadius_ = (float)radius;
	const int lastRadius = s->getToolLastInt(kSelStyleTool, kSelRadiusLastKey, -1);
	if (lastRadius > 0) lastSelRadius_ = (float)lastRadius;
	else if (selRadius_ > 0.f) lastSelRadius_ = selRadius_;
	const int shadow = s->getToolLastInt(kSelStyleTool, kSelShadowKey, -1);
	if (shadow >= 0) {
		selShadowW_ = std::clamp(shadow, 0, 64);
		if (selShadowW_ > 0) lastSelShadowW_ = selShadowW_;
	}
	const int color = s->getToolLastInt(kSelStyleTool, kSelShadowColorKey, INT_MIN);
	if (color != INT_MIN) selShadowColor_ = static_cast<uint32_t>(color);
}

void CutMask::saveSelectionStyle() const
{
	if (!rememberSelectionStyle()) return;
	auto* s = Setting::get();
	if (!s) return;
	s->setToolLastInt(kSelStyleTool, kSelRadiusKey, (int)std::lround(effectiveSelRadius()));
	s->setToolLastInt(kSelStyleTool, kSelRadiusLastKey, (int)std::lround(lastSelRadius_));
	s->setToolLastInt(kSelStyleTool, kSelShadowKey, selShadowW_);
	s->setToolLastInt(kSelStyleTool, kSelShadowColorKey, static_cast<int>(selShadowColor_));
}

InfoHit CutMask::hitInfoControl(POINT pos) const
{
	if (hideLabel || layoutRect.right <= layoutRect.left) return InfoHit::None;
	const float x = (float)pos.x, y = (float)pos.y;
	if (!ptIn(layoutRect, x, y)) return InfoHit::None;
	if (ptIn(lockBtnRect, x, y)) return InfoHit::Lock;
	if (ptIn(radiusBtnRect, x, y)) return InfoHit::Radius;
	if (selRadius_ > 0.f && ptIn(radiusSliderRect, x, y)) return InfoHit::RadiusSlider;
	if (selShadowW_ > 0 && ptIn(shadowSwatchRect, x, y)) return InfoHit::ShadowSwatch;
	if (ptIn(shadowBtnRect, x, y)) return InfoHit::Shadow;
	return InfoHit::None;
}

bool CutMask::infoTipAnchor(InfoHit hit, float& screenX, float& screenY) const
{
	const D2D1_RECT_F* r = nullptr;
	switch (hit) {
	case InfoHit::Lock: r = &lockBtnRect; break;
	case InfoHit::Radius: r = &radiusBtnRect; break;
	case InfoHit::Shadow: r = &shadowBtnRect; break;
	default: return false;
	}
	if (!r || r->right <= r->left) return false;
	screenX = (float)win->x + (r->left + r->right) * 0.5f;
	screenY = (float)win->y + r->top + 4.f * selectionDpi();
	return true;
}

bool CutMask::onInfoDown(POINT pos)
{
	// 点尺寸数字：直接进入输入态（回车应用 / ESC 取消）
	if (beginNumberEdit(pos)) return true;
	const auto hit = hitInfoControl(pos);
	if (hit == InfoHit::None) return false;
	infoDrag_ = (hit == InfoHit::RadiusSlider) ? hit : InfoHit::None;
	switch (hit) {
	case InfoHit::Lock: toggleAspectLock(); break;
	case InfoHit::Radius: toggleSelRadius(); break;
	case InfoHit::Shadow: toggleSelShadow(); break;
	case InfoHit::ShadowSwatch: pickShadowColor(); break;
	case InfoHit::RadiusSlider: setRadiusFromSliderX((float)pos.x); break;
	default: break;
	}
	return true;
}

// —— 信息栏尺寸数字：点一下就能改 ——
bool CutMask::hitSizeNumber(POINT pos) const
{
	// 注意：编辑中也要按真实矩形判定 —— 否则外部用「点别处就提交」的逻辑永远判不出来
	const float x = (float)pos.x, y = (float)pos.y;
	return ptIn(posXEditRect_, x, y) || ptIn(posYEditRect_, x, y)
		|| ptIn(sizeWEditRect_, x, y) || ptIn(sizeHEditRect_, x, y);
}

// 当前字段对应的数值（信息栏显示什么就取什么）
int CutMask::numFieldValue(NumField f) const
{
	switch (f) {
	case NumField::X: return (int)std::lround(maskRect.left);
	case NumField::Y: return (int)std::lround(maskRect.top);
	case NumField::Width: return (int)std::lround(maskRect.right - maskRect.left);
	case NumField::Height: return (int)std::lround(maskRect.bottom - maskRect.top);
	default: return 0;
	}
}

// Tab：X → Y → 宽 → 高 → X
void CutMask::cycleNumField()
{
	static const NumField order[] = { NumField::X, NumField::Y, NumField::Width, NumField::Height };
	int i = 0;
	for (int k = 0; k < 4; ++k) if (order[k] == numField_) { i = k; break; }
	numField_ = order[(i + 1) % 4];
	numBuf_ = std::to_wstring(numFieldValue(numField_));
	numFresh_ = true;
	win->refresh();
}

bool CutMask::beginNumberEdit(POINT pos)
{
	if (hideLabel || !hasRect()) return false;
	const float x = (float)pos.x, y = (float)pos.y;
	NumField f = NumField::None;
	if (ptIn(posXEditRect_, x, y)) f = NumField::X;
	else if (ptIn(posYEditRect_, x, y)) f = NumField::Y;
	else if (ptIn(sizeWEditRect_, x, y)) f = NumField::Width;
	else if (ptIn(sizeHEditRect_, x, y)) f = NumField::Height;
	if (f == NumField::None) return false;
	numField_ = f;
	numBuf_ = std::to_wstring(numFieldValue(f));
	numFresh_ = true;   // 第一个数字键直接替换原值
	win->refresh();
	return true;
}

bool CutMask::numberEditKey(UINT vk)
{
	if (numField_ == NumField::None) return false;
	switch (vk) {
	case VK_RETURN: commitNumberEdit(); return true;
	case VK_ESCAPE: cancelNumberEdit(); return true;
	case VK_TAB: {
		// 在「X / Y / 宽 / 高」之间轮换，带着当前值过去
		cycleNumField();
		return true;
	}
	case VK_BACK:
		if (!numBuf_.empty()) numBuf_.pop_back();
		numFresh_ = false;
		win->refresh();
		return true;
	default:
		// 编辑态把所有按键都吃掉：数字本身由 WM_CHAR 送进来，其余键不该再触发工具快捷键
		return true;
	}
}

bool CutMask::numberEditChar(UINT ch)
{
	if (numField_ == NumField::None) return false;
	if (ch >= L'0' && ch <= L'9') {
		if (numFresh_) { numBuf_.clear(); numFresh_ = false; }
		if (numBuf_.size() < 5) numBuf_.push_back((wchar_t)ch);
		win->refresh();
	}
	return true;
}

void CutMask::cancelNumberEdit()
{
	if (numField_ == NumField::None) return;
	numField_ = NumField::None;
	numBuf_.clear();
	numFresh_ = false;
	win->refresh();
}

void CutMask::commitNumberEdit()
{
	if (numField_ == NumField::None) return;
	const NumField f = numField_;
	const int v = _wtoi(numBuf_.c_str());
	numField_ = NumField::None;
	numBuf_.clear();
	numFresh_ = false;
	if (v <= 0) { win->refresh(); return; }

	// 信息栏显示的就是物理像素，用户输入也按物理像素算
	// 坐标（X/Y）= 整体平移，宽高 = 左上角锚点不动往右下长
	if (f == NumField::X || f == NumField::Y) {
		if (f == NumField::X) {
			const float w = maskRect.right - maskRect.left;
			const float left = std::clamp((float)v, 0.f, std::max(0.f, (float)win->w - w));
			maskRect.left = left;
			maskRect.right = left + w;
		}
		else {
			const float h = maskRect.bottom - maskRect.top;
			const float top = std::clamp((float)v, 0.f, std::max(0.f, (float)win->h - h));
			maskRect.top = top;
			maskRect.bottom = top + h;
		}
	}
	else {
		const float maxW = std::max(1.f, (float)win->w - maskRect.left);
		const float maxH = std::max(1.f, (float)win->h - maskRect.top);
		float w = maskRect.right - maskRect.left;
		float h = maskRect.bottom - maskRect.top;
		if (f == NumField::Width) w = std::clamp((float)v, 1.f, maxW);
		else                      h = std::clamp((float)v, 1.f, maxH);

		// 锁定比例时另一条边等比跟着变
		if (lockRatio_ > 0.f) {
			if (f == NumField::Width) h = std::clamp(w * lockRatio_, 1.f, maxH);
			else                      w = std::clamp(h / lockRatio_, 1.f, maxW);
		}
		maskRect.right = maskRect.left + w;
		maskRect.bottom = maskRect.top + h;
	}

	makeLayout();
	refreshLabel();
	if (onRectMoved) onRectMoved();
	win->refresh();
}

bool CutMask::onInfoMove(POINT pos)
{
	if (infoDrag_ != InfoHit::RadiusSlider) return false;
	setRadiusFromSliderX((float)pos.x);
	return true;
}

void CutMask::onInfoUp()
{
	if (infoDrag_ == InfoHit::RadiusSlider) saveSelectionStyle();
	infoDrag_ = InfoHit::None;
}

void CutMask::startMakeRect(POINT pos)
{
	pressPos = pos;
	// 按下定格到逻辑目标，避免补间还在跑
	snapHoverTarget();
	makeLayout();
}

void CutMask::makeRect(POINT pos)
{
	clearHoverAnim();
	hoverTarget_ = {};
	hoverPath_.clear();
	hoverLevel_ = 0;
	hoverLock_ = false;
	hoverPicking_ = false;
	auto [left, right] = std::minmax(pressPos.x, pos.x);
	auto [top, bottom] = std::minmax(pressPos.y, pos.y);
	maskRect.left = (float)left;
	maskRect.right = (float)right;
	maskRect.top = (float)top;
	maskRect.bottom = (float)bottom;
	// 录制期：框选按"起点所在那块屏"约束，框不能跨到交界上去
	clampToSingleMonitor(maskRect, &pressPos);
	makeLayout();
	win->refresh();
}

bool CutMask::hasRect() const
{
	return maskRect.right > maskRect.left && maskRect.bottom > maskRect.top;
}

// 录制期开关：打开时收集一次显示器列表（会话期间不跟踪热插拔 —— 录制过程中不会改变屏幕布局）
void CutMask::setSingleMonitorMode(bool on)
{
	monitorLocked_ = on;
	if (!on) return;
	monitorsDesk_.clear();
	EnumDisplayMonitors(nullptr, nullptr,
		[](HMONITOR mon, HDC, LPRECT, LPARAM lp) -> BOOL {
			auto* out = reinterpret_cast<std::vector<D2D1_RECT_F>*>(lp);
			MONITORINFO mi{ sizeof(MONITORINFO) };
			if (GetMonitorInfoW(mon, &mi)) {
				out->push_back(D2D1::RectF((float)mi.rcMonitor.left, (float)mi.rcMonitor.top,
					(float)mi.rcMonitor.right, (float)mi.rcMonitor.bottom));
			}
			return TRUE;
		}, reinterpret_cast<LPARAM>(&monitorsDesk_));
}

bool CutMask::clampToSingleMonitor(D2D1_RECT_F& r, const POINT* hostPoint,
	const D2D1_RECT_F* keepIfNoFit) const
{
	if (!monitorLocked_ || monitorsDesk_.empty() || !win) return false;
	// 选区坐标是宿主客户区坐标，显示器矩形是虚拟桌面坐标：先换算再加回去
	const float ox = (float)win->x, oy = (float)win->y;
	// 找"该归属的那块屏"：优先调用方给的定屏点（光标 / 框选起点），否则用选区中心
	auto monitorAt = [this](float x, float y) -> const D2D1_RECT_F* {
		for (const auto& m : monitorsDesk_) {
			if (x >= m.left && x < m.right && y >= m.top && y < m.bottom) return &m;
		}
		return nullptr;
	};
	float cx = 0.f, cy = 0.f;
	if (hostPoint) { cx = ox + (float)hostPoint->x;          cy = oy + (float)hostPoint->y; }
	else           { cx = ox + (r.left + r.right) * 0.5f;    cy = oy + (r.top + r.bottom) * 0.5f; }
	const D2D1_RECT_F* host = monitorAt(cx, cy);
	// 该屏换不过去（与采集目标不同显卡）→ 退回**上一位置**所在的那块屏，表现为停留在原屏边缘；
	// 与录制侧同一条取舍，避免出现"选区已移过去、录制画面仍在原屏"
	if (host && canSwitchToMonitor) {
		const RECT hostRect{ (LONG)host->left, (LONG)host->top, (LONG)host->right, (LONG)host->bottom };
		if (!canSwitchToMonitor(hostRect)) {
			const D2D1_RECT_F* prev = keepIfNoFit
				? monitorAt(ox + (keepIfNoFit->left + keepIfNoFit->right) * 0.5f,
					oy + (keepIfNoFit->top + keepIfNoFit->bottom) * 0.5f)
				: nullptr;
			if (!prev) return false;   // 无法判定归属时不施加约束（避免把选区移到预料之外的位置）
			host = prev;
		}
	}
	if (!host) return false;
	const float w0 = r.right - r.left;
	const float h0 = r.bottom - r.top;
	// 选区比目标屏还大：录制侧换不过去（采集帧尺寸不可变，装不下就会录进屏外），
	// 所以这里也不让它挪过去 —— 整体拖动/鼠标跟随时原样退回；框选/跨屏进录屏时收小
	if (w0 > host->right - host->left || h0 > host->bottom - host->top) {
		if (keepIfNoFit) {
			if (rectEq(*keepIfNoFit, r, 0.01f)) return false;
			r = *keepIfNoFit;
			return true;
		}
	}
	const float w = std::min(w0, host->right - host->left);
	const float h = std::min(h0, host->bottom - host->top);
	const float l = std::clamp(ox + r.left, host->left, host->right - w);
	const float t = std::clamp(oy + r.top, host->top, host->bottom - h);
	const D2D1_RECT_F out{ l - ox, t - oy, l - ox + w, t - oy + h };
	if (rectEq(out, r, 0.01f)) return false;
	r = out;
	return true;
}

bool CutMask::snapToSingleMonitor()
{
	if (!monitorLocked_) return false;
	D2D1_RECT_F r = maskRect;
	if (!clampToSingleMonitor(r)) return false;
	maskRect = r;
	makeLayout();
	win->refresh();
	return true;
}

void CutMask::clearRect()
{
	clearHoverAnim();
	hoverTarget_ = {};
	hoverPath_.clear();
	hoverLevel_ = 0;
	hoverLock_ = false;
	hoverPicking_ = false;
	lastHoverQueryMs_ = 0;
	lastHoverQueryPos_ = {};
	maskRect = {};
	layoutPos = nullptr;
	layoutSize = nullptr;
	radiusValueLayout = nullptr;
	hideLabel = false;
	lockRatio_ = 0.f;
	selRadius_ = 0.f;
	selShadowW_ = 0;
	if (rememberSelectionStyle()) loadSelectionStyle();
	lockBtnRect = radiusBtnRect = radiusSliderRect = radiusValueRect = {};
	shadowBtnRect = shadowSwatchRect = splitterRect = {};
	sizeTextX_ = 0.f;
	infoDrag_ = InfoHit::None;
	labelIx_ = labelIy_ = -1;
	labelIw_ = labelIh_ = -1;
}

void CutMask::cancelAdjust()
{
	if (adjustHit == MaskHit::None) return;
	maskRect = adjustStartRect;
	adjustHit = MaskHit::None;
	makeLayout();
	win->refresh();
}

void CutMask::endAdjust()
{
	if (adjustHit == MaskHit::None) return;
	adjustHit = MaskHit::None;
	makeLayout();
}

bool CutMask::translateBy(float dx, float dy, const POINT* hostPoint)
{
	if (!hasRect()) return false;
	const D2D1_RECT_F prev = maskRect;   // 挪到"装不下它的屏"上时原样退回（与录制侧同一取舍）
	const float bw = maskRect.right - maskRect.left;
	const float bh = maskRect.bottom - maskRect.top;
	float nl = maskRect.left + dx;
	float nt = maskRect.top + dy;
	nl = std::clamp(nl, 0.f, std::max(0.f, (float)win->w - bw));
	nt = std::clamp(nt, 0.f, std::max(0.f, (float)win->h - bh));
	if (nl == maskRect.left && nt == maskRect.top) return false;
	maskRect.left = nl;
	maskRect.top = nt;
	maskRect.right = nl + bw;
	maskRect.bottom = nt + bh;
	// 录制期：整体平移按"该归属的那块屏"约束 —— 跨屏时整块贴到新屏里，不会横跨交界
	clampToSingleMonitor(maskRect, hostPoint, &prev);
	makeLayout();
	if (onRectMoved) onRectMoved();   // 录制中：把平移同步给采集线程的裁剪框
	return true;
}

MaskHit CutMask::hitTest(POINT pos) const
{
	if (!hasRect()) return MaskHit::None;
	const float band = hitBandLogical * selectionDpi();
	const auto& r = maskRect;
	const float x = (float)pos.x, y = (float)pos.y;
	const bool nearL = x >= r.left - band && x <= r.left + band;
	const bool nearR = x >= r.right - band && x <= r.right + band;
	const bool nearT = y >= r.top - band && y <= r.top + band;
	const bool nearB = y >= r.bottom - band && y <= r.bottom + band;
	const bool inX = x >= r.left - band && x <= r.right + band;
	const bool inY = y >= r.top - band && y <= r.bottom + band;
	if (nearL && nearT) return MaskHit::TopLeft;
	if (nearR && nearT) return MaskHit::TopRight;
	if (nearR && nearB) return MaskHit::BottomRight;
	if (nearL && nearB) return MaskHit::BottomLeft;
	if (nearL && inY) return MaskHit::Left;
	if (nearR && inY) return MaskHit::Right;
	if (nearT && inX) return MaskHit::Top;
	if (nearB && inX) return MaskHit::Bottom;
	if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) return MaskHit::Inside;
	return MaskHit::None;
}

POINT CutMask::edgePointNear(POINT pos) const
{
	POINT p = pos;
	const LONG l = (LONG)std::lround(maskRect.left);
	const LONG t = (LONG)std::lround(maskRect.top);
	const LONG r = (LONG)std::lround(maskRect.right);
	const LONG b = (LONG)std::lround(maskRect.bottom);
	switch (adjustHit) {
	case MaskHit::Left: p.x = l; break;
	case MaskHit::Right: p.x = r; break;
	case MaskHit::Top: p.y = t; break;
	case MaskHit::Bottom: p.y = b; break;
	case MaskHit::TopLeft: p.x = l; p.y = t; break;
	case MaskHit::TopRight: p.x = r; p.y = t; break;
	case MaskHit::BottomRight: p.x = r; p.y = b; break;
	case MaskHit::BottomLeft: p.x = l; p.y = b; break;
	default: break;
	}
	return p;
}

void CutMask::startAdjust(POINT pos)
{
	adjustHit = hitTest(pos);
	adjustPressPos = pos;
	adjustStartRect = maskRect;
	// 按下只"选中"这条边/角（光标变 ↔），矩形一个像素都不动；
	// 真正拖出阈值之后才在 adjust() 里按位移改尺寸。
	// 以前这里会立刻 adjust(pos) 一次，把边直接吸到光标处 —— 只要按下点没正好压在
	// 边线的正中间（命中带 ±14 逻辑像素），刚调好的边就会被按歪。
	adjustDragging = false;
}

// 画幅锁定（录屏开录）时拖边框：没有"改大小"这件事，按整体平移起拖。
// 强制把方向记成 Inside，adjust() 走的是平移分支。
void CutMask::startDragMove(POINT pos)
{
	adjustHit = MaskHit::Inside;
	adjustPressPos = pos;
	adjustStartRect = maskRect;
}

// 拖拽中微调。拖拽结果 = adjustStartRect + (指针 - adjustPressPos)：
// 所以把位移直接加到「起点矩形」上，就等于把这次拖动又往前推了一点，
// 下一次鼠标移动会从新位置继续 —— 不会把选区弹回原位。
bool CutMask::nudgeDuringDrag(float dx, float dy)
{
	if (adjustHit == MaskHit::None) return false;
	if (dx == 0.f && dy == 0.f) return false;
	switch (adjustHit) {
	case MaskHit::Inside:
		adjustStartRect.left += dx;  adjustStartRect.right += dx;
		adjustStartRect.top += dy;   adjustStartRect.bottom += dy;
		break;
	case MaskHit::Left:   adjustStartRect.left += dx; break;
	case MaskHit::Right:  adjustStartRect.right += dx; break;
	case MaskHit::Top:    adjustStartRect.top += dy; break;
	case MaskHit::Bottom: adjustStartRect.bottom += dy; break;
	case MaskHit::TopLeft:     adjustStartRect.left += dx;  adjustStartRect.top += dy; break;
	case MaskHit::TopRight:    adjustStartRect.right += dx; adjustStartRect.top += dy; break;
	case MaskHit::BottomRight: adjustStartRect.right += dx; adjustStartRect.bottom += dy; break;
	case MaskHit::BottomLeft:  adjustStartRect.left += dx;  adjustStartRect.bottom += dy; break;
	default: return false;
	}
	// 捏边/角时还没拖出阈值就改不了尺寸：微调算"已经在拖"
	if (adjustHit != MaskHit::Inside) adjustDragging = true;
	adjust(adjustPressPos);   // 走原来的夹紧 / 最小尺寸 / 比例锁逻辑
	return true;
}

void CutMask::adjust(POINT pos)
{	if (adjustHit == MaskHit::None) return;
	const float px = (float)pos.x, py = (float)pos.y;
	const float dx = px - (float)adjustPressPos.x;
	const float dy = py - (float)adjustPressPos.y;
	// 「按下不移动」：命中边/角后先要拖出一点距离才真的开始改（阈值和框选抖动同一口径）。
	// 阈值内返回 → 点按、以及按下时的手抖都不会碰到边。
	if (adjustHit != MaskHit::Inside && !adjustDragging) {
		if (std::fabs(dx) + std::fabs(dy) <= adjustDragThreshold) return;
		adjustDragging = true;
	}

	D2D1_RECT_F r = adjustStartRect;
	if (adjustHit == MaskHit::Inside) {
		const float rw = r.right - r.left;
		const float rh = r.bottom - r.top;
		const float left = std::clamp(r.left + px - (float)adjustPressPos.x, 0.f, win->w - rw);
		const float top = std::clamp(r.top + py - (float)adjustPressPos.y, 0.f, win->h - rh);
		r = D2D1::RectF(left, top, left + rw, top + rh);
	}
	else {
		// 边/角：按下时的边 + 指针位移（保留抓取偏移），不再"边 = 光标位置"。
		switch (adjustHit) {
		case MaskHit::Left: r.left += dx; break;
		case MaskHit::Right: r.right += dx; break;
		case MaskHit::Top: r.top += dy; break;
		case MaskHit::Bottom: r.bottom += dy; break;
		case MaskHit::TopLeft: r.left += dx; r.top += dy; break;
		case MaskHit::TopRight: r.right += dx; r.top += dy; break;
		case MaskHit::BottomRight: r.right += dx; r.bottom += dy; break;
		case MaskHit::BottomLeft: r.left += dx; r.bottom += dy; break;
		default: break;
		}
		// 夹进窗口：拖动中越界的那条边停在画布边缘（等价于原来"把光标夹进窗口"）
		r.left = std::clamp(r.left, 0.f, win->w);
		r.right = std::clamp(r.right, 0.f, win->w);
		r.top = std::clamp(r.top, 0.f, win->h);
		r.bottom = std::clamp(r.bottom, 0.f, win->h);
		const float l = std::min(r.left, r.right), rr = std::max(r.left, r.right);
		const float t = std::min(r.top, r.bottom), b = std::max(r.top, r.bottom);
		r = D2D1::RectF(l, t, rr, b);
		const bool moveLeft = adjustHit == MaskHit::Left || adjustHit == MaskHit::TopLeft || adjustHit == MaskHit::BottomLeft;
		const bool moveTop = adjustHit == MaskHit::Top || adjustHit == MaskHit::TopLeft || adjustHit == MaskHit::TopRight;
		if (r.right - r.left < minSize) {
			if (moveLeft) r.left = r.right - minSize;
			else r.right = r.left + minSize;
		}
		if (r.bottom - r.top < minSize) {
			if (moveTop) r.top = r.bottom - minSize;
			else r.bottom = r.top + minSize;
		}
		applyAspectLock(r);
	}
	// 录制期：整体拖动按"光标所在那块屏"约束（鼠标一到另一块屏，选区整块过去）；
	// 拖边/拖角按中心定屏（正在改尺寸时不该被光标带得整块跳）
	const bool movingInside = (adjustHit == MaskHit::Inside);
	clampToSingleMonitor(r, movingInside ? &pos : nullptr, movingInside ? &maskRect : nullptr);
	if (r.left == maskRect.left && r.top == maskRect.top &&
		r.right == maskRect.right && r.bottom == maskRect.bottom) return;
	maskRect = r;
	makeLayout();
	if (onRectMoved) onRectMoved();   // 录制中：整体拖动时的平移同步（尺寸在录制期是锁死的）
}

void CutMask::refreshLabel()
{
	if (!hasRect()) return;
	makeLayout();
}

void CutMask::paintDim(ID2D1DeviceContext* ctx) const
{
	// 全屏路径挖洞，避免四块矩形交界露缝
	const float ww = (float)win->w, hh = (float)win->h;
	const float holeW = maskRect.right - maskRect.left;
	const float holeH = maskRect.bottom - maskRect.top;
	if (holeW <= 1.f || holeH <= 1.f) {
		ctx->FillRectangle(D2D1::RectF(0.f, 0.f, ww, hh), brushBg.Get());
		return;
	}

	auto factory = Ling::D2D::get()->d2dFactory;
	ComPtr<ID2D1RectangleGeometry> fullGeo;
	ComPtr<ID2D1Geometry> holeGeo;
	ComPtr<ID2D1PathGeometry> dimGeo;
	ComPtr<ID2D1GeometrySink> sink;
	if (FAILED(factory->CreateRectangleGeometry(D2D1::RectF(0.f, 0.f, ww, hh), fullGeo.GetAddressOf())))
		return;

	const float rad = effectiveRadiusPx(holeW, holeH);
	if (rad > 0.5f) {
		ComPtr<ID2D1RoundedRectangleGeometry> rr;
		if (FAILED(factory->CreateRoundedRectangleGeometry(
				D2D1::RoundedRect(maskRect, rad, rad), rr.GetAddressOf())))
			return;
		holeGeo = rr;
	}
	else {
		ComPtr<ID2D1RectangleGeometry> rect;
		if (FAILED(factory->CreateRectangleGeometry(maskRect, rect.GetAddressOf())))
			return;
		holeGeo = rect;
	}

	if (FAILED(factory->CreatePathGeometry(dimGeo.GetAddressOf()))) return;
	if (FAILED(dimGeo->Open(sink.GetAddressOf()))) return;
	if (FAILED(fullGeo->CombineWithGeometry(holeGeo.Get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr, sink.Get())))
		return;
	sink->Close();
	ctx->FillGeometry(dimGeo.Get(), brushBg.Get());
}

void CutMask::paintSelShadow(ID2D1DeviceContext* ctx) const
{
	// 拖边/平移中不画；抬手后 endAdjust 清掉 adjustHit
	if (selShadowW_ <= 0 || adjustHit != MaskHit::None) return;
	const float w = maskRect.right - maskRect.left;
	const float h = maskRect.bottom - maskRect.top;
	const float rad = std::clamp(effectiveRadiusPx(w, h), 0.f, (std::min)(w, h) * 0.5f);
	const float dy = ShadowBlur::offsetY(selShadowW_);

	// 预览与导出共用同一个连续的柔化阴影轮廓。选区足够大时只生成一张覆盖圆角与模糊
	// 支持半径的九宫格母图，绘制时按当前尺寸拉伸中段；母图只随圆角/宽度/颜色变化，
	// 与选区大小无关。选区本身小于两个圆角+模糊边时退回整张计算，此时面积很小、成本可控。
	const int ix = (int)std::floor(maskRect.left);
	const int iy = (int)std::floor(maskRect.top);
	const int contentW = std::max(1, (int)std::ceil(maskRect.right) - ix);
	const int contentH = std::max(1, (int)std::ceil(maskRect.bottom) - iy);
	const int pad = ShadowBlur::padding(selShadowW_);
	const int margin = 3 * ShadowBlur::kernelRadius(selShadowW_) + 2;
	const float tileNeed = rad * 2.f + (float)margin * 2.f;
	const bool slice = (float)contentW >= tileNeed && (float)contentH >= tileNeed;
	const int refContent = std::max(2, (int)std::ceil(rad * 2.f) + margin * 2 + 2);
	const int cacheW = slice ? 0 : contentW;
	const int cacheH = slice ? 0 : contentH;
	auto* d2d = Ling::D2D::get();
	if (!selShadowBitmap_ || selShadowCacheW_ != cacheW || selShadowCacheH_ != cacheH
		|| selShadowCacheStrength_ != selShadowW_
		|| std::fabs(selShadowCacheRadius_ - rad) > 0.01f
		|| selShadowCacheColor_ != selShadowColor_) {
		selShadowBitmap_.Reset();
		Ling::Color base(selShadowColor_);
		auto pixels = slice
			? ShadowBlur::make(refContent, refContent, pad, rad, dy, selShadowW_, base.r, base.g, base.b, base.a)
			: ShadowBlur::make(contentW, contentH, pad, rad, dy, selShadowW_, base.r, base.g, base.b, base.a);
		if (pixels.width <= 0 || pixels.height <= 0) return;
		D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
			D2D1_BITMAP_OPTIONS_NONE,
			D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
			96.f, 96.f);
		d2d->deviceContext->CreateBitmap(D2D1::SizeU((UINT32)pixels.width, (UINT32)pixels.height),
			pixels.bgra.data(), (UINT32)pixels.width * 4u, &props, selShadowBitmap_.GetAddressOf());
		if (!selShadowBitmap_) return;
		selShadowCacheW_ = cacheW;
		selShadowCacheH_ = cacheH;
		selShadowCacheStrength_ = selShadowW_;
		selShadowCacheRadius_ = rad;
		selShadowCacheColor_ = selShadowColor_;
	}

	auto factory = Ling::D2D::get()->d2dFactory;
	ComPtr<ID2D1RectangleGeometry> outerGeo;
	ComPtr<ID2D1Geometry> holeGeo;
	ComPtr<ID2D1PathGeometry> clipGeo;
	ComPtr<ID2D1GeometrySink> sink;
	const D2D1_RECT_F extent{
		maskRect.left - pad, maskRect.top - pad, maskRect.right + pad, maskRect.bottom + pad
	};
	if (FAILED(factory->CreateRectangleGeometry(extent, outerGeo.GetAddressOf()))) return;
	if (rad > 0.5f) {
		ComPtr<ID2D1RoundedRectangleGeometry> rr;
		if (FAILED(factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(maskRect, rad, rad), rr.GetAddressOf()))) return;
		holeGeo = rr;
	}
	else {
		ComPtr<ID2D1RectangleGeometry> rect;
		if (FAILED(factory->CreateRectangleGeometry(maskRect, rect.GetAddressOf()))) return;
		holeGeo = rect;
	}
	if (FAILED(factory->CreatePathGeometry(clipGeo.GetAddressOf()))) return;
	if (FAILED(clipGeo->Open(sink.GetAddressOf()))) return;
	if (FAILED(outerGeo->CombineWithGeometry(holeGeo.Get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr, sink.Get()))) return;
	sink->Close();

	const auto oldAA = ctx->GetAntialiasMode();
	ctx->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
	ctx->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clipGeo.Get()), nullptr);
	if (!slice) {
		ctx->DrawBitmap(selShadowBitmap_.Get(),
			D2D1::RectF((float)(ix - pad), (float)(iy - pad),
				(float)(ix - pad + contentW + 2 * pad),
				(float)(iy - pad + contentH + 2 * pad)));
	}
	else {
		// 九宫格：四角原尺寸，四边沿直边方向拉伸，中心填充；选区或悬停补间改尺寸时只重绘母图。
		const float refBitmap = (float)(refContent + 2 * pad);
		const float totalW = (float)(contentW + 2 * pad);
		const float totalH = (float)(contentH + 2 * pad);
		const float corner = (float)pad + rad + (float)margin;
		const float top = (float)pad + dy + rad + (float)margin;
		const float bottom = (float)pad - dy + rad + (float)margin;
		const float centerDstW = std::max(0.f, totalW - 2.f * corner);
		const float centerDstH = std::max(0.f, totalH - top - bottom);
		const float originX = (float)(ix - pad);
		const float originY = (float)(iy - pad);
		const float srcX[4]{ 0.f, corner, refBitmap - corner, refBitmap };
		const float srcY[4]{ 0.f, top, refBitmap - bottom, refBitmap };
		const float dstX[4]{ originX, originX + corner, originX + corner + centerDstW, originX + totalW };
		const float dstY[4]{ originY, originY + top, originY + top + centerDstH, originY + totalH };
		for (int row = 0; row < 3; ++row) {
			if (dstY[row + 1] - dstY[row] <= 0.01f) continue;
			for (int col = 0; col < 3; ++col) {
				if (dstX[col + 1] - dstX[col] <= 0.01f) continue;
				const D2D1_RECT_F src{ srcX[col], srcY[row], srcX[col + 1], srcY[row + 1] };
				const D2D1_RECT_F dst{ dstX[col], dstY[row], dstX[col + 1], dstY[row + 1] };
				ctx->DrawBitmap(selShadowBitmap_.Get(), dst, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &src);
			}
		}
	}
	ctx->PopLayer();
	ctx->SetAntialiasMode(oldAA);
}

void CutMask::paintInfoIcons(ID2D1DeviceContext* ctx)
{
	auto drawIcon = [&](IDWriteTextLayout* lay, const D2D1_RECT_F& r, bool active) {
		if (!lay || r.right <= r.left) return;
		brushIcon->SetColor(Ling::Color(active ? Icon::ColorActive : ToolbarTheme::infoIconMuted).getD2DColor());
		ctx->DrawTextLayout({ r.left, r.top }, lay, brushIcon.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
	};
	drawIcon(lockRatio_ > 0.f ? lockLayout.Get() : unlockLayout.Get(), lockBtnRect, lockRatio_ > 0.f);
	drawIcon(radiusLayout.Get(), radiusBtnRect, selRadius_ > 0.f);
	drawIcon(shadowLayout.Get(), shadowBtnRect, selShadowW_ > 0);

	// 与 Ling::Slider 同一套：圆角滑条（轨 4 / 钮 14 / 深轨·绿进度·浅钮）
	if (selRadius_ > 0.f && radiusSliderRect.right > radiusSliderRect.left) {
		const float w = radiusSliderRect.right - radiusSliderRect.left;
		const float h = radiusSliderRect.bottom - radiusSliderRect.top;
		const float r = sliderThumbR * selectionDpi();
		const float th = sliderTrackH * selectionDpi();
		const float len = w - 2.f * r;
		if (len > 0.f) {
			const float cy = radiusSliderRect.top + h * 0.5f;
			const float trackTop = cy - th * 0.5f;
			const float maxRadius = maxSelRadius();
			const float ratio = maxRadius <= 1.f ? 1.f
				: std::clamp((effectiveSelRadius() - 1.f) / (maxRadius - 1.f), 0.f, 1.f);
			const float cx = radiusSliderRect.left + r + ratio * len;
			const float trackL = radiusSliderRect.left + r;
			ctx->FillRoundedRectangle(
				D2D1::RoundedRect(D2D1::RectF(trackL, trackTop, trackL + len, trackTop + th), th * 0.5f, th * 0.5f),
				brushSliderTrack.Get());
			if (ratio > 0.f) {
				ctx->FillRoundedRectangle(
					D2D1::RoundedRect(D2D1::RectF(trackL, trackTop, trackL + ratio * len, trackTop + th), th * 0.5f, th * 0.5f),
					brushSliderFill.Get());
			}
			ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brushSliderThumb.Get());
		}
		if (radiusValueLayout && radiusValueRect.right > radiusValueRect.left) {
			ctx->DrawTextLayout({ radiusValueRect.left, radiusValueRect.top }, radiusValueLayout.Get(),
				brushText.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
		}
	}

	if (selShadowW_ > 0 && shadowSwatchRect.right > shadowSwatchRect.left) {
		// 与截图工具栏颜色触发块共用同一绘制：棋盘格透明显色、按真实 alpha 叠色、
		// 18px/2px 圆角，仅 RGB 为白色时才描边。投影的 alpha 也在这里真实展示。
		Ling::Color c(selShadowColor_);
		const bool white = (selShadowColor_ & 0xFFFFFF00u) == 0xFFFFFF00u;
		const Ling::Color outline(white ? 0xA8A8A8FFu : 0u);
		PaintColorSwatch(ctx, shadowSwatchRect.left, shadowSwatchRect.top,
			shadowSwatchRect.right - shadowSwatchRect.left,
			shadowSwatchRect.bottom - shadowSwatchRect.top, selectionDpi(), c,
			white ? 1.f : 0.f, outline, ToolbarTheme::swatchRadius);
	}
}

void CutMask::paintDimLayer(ID2D1DeviceContext* ctx)
{
	if (!hasRect()) return;
	if (showDim) paintDim(ctx);
}

void CutMask::paint(ID2D1DeviceContext* ctx, bool withDim)
{
	if (!hasRect()) return;
	if (withDim && showDim) paintDim(ctx);
	if (showBorder) paintSelShadow(ctx);
	if (showBorder) paintBorder(ctx);
	if (showHandles) paintHandles(ctx);
	paintLabel(ctx);
	// 码角标画在最上层：它要能点，压住信息栏一点也比"看得见点不着"强
	paintCodeBadges(ctx);
}

void CutMask::setCodeBadges(std::vector<CodeBadge> badges)
{
	codeBadges_ = std::move(badges);
	if (codeHover_ >= (int)codeBadges_.size()) codeHover_ = -1;
}

void CutMask::clearCodeBadges()
{
	codeBadges_.clear();
	codeHover_ = -1;
}

int CutMask::hitCodeBadge(POINT pos) const
{
	// 角标本体以外再放宽 2 DIP：小按钮不好点，手一抖就点空
	const float pad = 2.f * selectionDpi();
	for (size_t i = 0; i < codeBadges_.size(); ++i) {
		const auto& r = codeBadges_[i].rect;
		if ((float)pos.x >= r.left - pad && (float)pos.x < r.right + pad
			&& (float)pos.y >= r.top - pad && (float)pos.y < r.bottom + pad)
			return (int)i;
	}
	return -1;
}

void CutMask::paintCodeBadges(ID2D1DeviceContext* ctx)
{
	if (codeBadges_.empty()) return;
	// 实色绿底 + 纯白字形：不跟主题走，也不做半透明。二维码本身是黑白高对比图，
	// 任何半透明色落在模块上都会被"吃掉"一半，看起来就像没渲染。绿是应用自己的强调色，
	// 和选框同色，用户一看就知道这是"本软件的东西"，不是截图内容。
	constexpr uint32_t kFill = 0x2FB24FFF;      // 常态
	constexpr uint32_t kFillHot = 0x36C95AFF;   // 停悬
	constexpr uint32_t kGlyph = 0xFFFFFFFFu;

	auto d2d = Ling::D2D::get();
	auto* iconFormat = d2d->getTextFormat(Icon::Family);
	ComPtr<ID2D1SolidColorBrush> brush;
	ComPtr<ID2D1SolidColorBrush> shadow;
	ComPtr<ID2D1SolidColorBrush> ring;

	// 字形容器固定 26 DIP（字号 21 DIP）—— 跟按钮尺寸解耦，换多大的底都不改字形观感
	const float dpiSel = selectionDpi();
	if (std::fabs(dpiSel - codeIconDpi_) > 0.01f) {
		codeIconDpi_ = dpiSel;
		codeIconLayout.Reset();
	}
	const float iconSlot = 26.f * dpiSel;
	if (!codeIconLayout) {
		d2d->dwriteFactory->CreateTextLayout(Icon::Qrcode, 1, iconFormat,
			iconSlot, iconSlot, codeIconLayout.GetAddressOf());
		if (codeIconLayout) {
			codeIconLayout->SetFontSize(21.f * selectionDpi(), { 0, 1 });
			codeIconLayout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
			codeIconLayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
		}
	}

	for (size_t i = 0; i < codeBadges_.size(); ++i) {
		const auto& badge = codeBadges_[i];
		const float bw = badge.rect.right - badge.rect.left;
		const float bh = badge.rect.bottom - badge.rect.top;
		if (bw < 2.f || bh < 2.f) continue;
		const bool hover = ((int)i == codeHover_);
		const float radius = (std::min)(12.f * selectionDpi(), bw * 0.28f);

		if (!brush) {
			if (FAILED(ctx->CreateSolidColorBrush(Ling::Color(hover ? kFillHot : kFill).getD2DColor(),
				brush.GetAddressOf())))
				return;
		}
		brush->SetColor(Ling::Color(hover ? kFillHot : kFill).getD2DColor());
		// 落下的一点影子：按钮压在黑白模块上，没有它就像画在码里的一个洞
		if (!shadow)
			ctx->CreateSolidColorBrush(Ling::Color(0x00000059u).getD2DColor(), shadow.GetAddressOf());
		if (shadow) {
			const float s = 2.f * selectionDpi();
			ctx->FillRoundedRectangle(
				D2D1::RoundedRect(D2D1::RectF(badge.rect.left, badge.rect.top + s,
					badge.rect.right, badge.rect.bottom + s), radius, radius), shadow.Get());
		}
		// 直接实心填充：paintInfoBar 走的是"2× 超采样再缩回来"那套（给半透明栏用的），
		// 实色按钮不需要，而且那条路会把颜色按混合算一遍，落在这张画布上偏灰。
		ctx->FillRoundedRectangle(D2D1::RoundedRect(badge.rect, radius, radius), brush.Get());

		// 一圈白色描边：贴着底边外沿画，让按钮在深色画面/绿色画面上都能和背景切开
		if (!ring)
			ctx->CreateSolidColorBrush(Ling::Color(0xFFFFFFFFu).getD2DColor(), ring.GetAddressOf());
		if (ring) {
			const float sw = 2.f * selectionDpi();
			const float hw = sw * 0.5f;
			const D2D1_RECT_F edge{
				badge.rect.left + hw, badge.rect.top + hw, badge.rect.right - hw, badge.rect.bottom - hw };
			ctx->DrawRoundedRectangle(
				D2D1::RoundedRect(edge, (std::max)(0.f, radius - hw), (std::max)(0.f, radius - hw)), ring.Get(), sw);
		}

		// 二维码和条码用同一个字形：这是"这里有码，点一下看内容"的入口，
		// 不靠图标区分码型 —— 内容出来自然就看见了。
		brush->SetColor(Ling::Color(kGlyph).getD2DColor());
		if (codeIconLayout)
			ctx->DrawTextLayout(
				{ badge.rect.left + (bw - iconSlot) * 0.5f, badge.rect.top + (bh - iconSlot) * 0.5f },
				codeIconLayout.Get(), brush.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
	}
}


// 录制期：选框描边改由独立的"排除捕获"窗口调用本函数绘制。
// 主窗口仍然画遮罩、标注、鼠标高亮（这些要被录进视频），于是屏幕上选框还在、视频里没有它。
// 录制中选区已锁定（不能拖边/调角），所以四周控点不再绘制，只留一圈描边。
void CutMask::paintChrome(ID2D1DeviceContext* ctx, bool borderOutside)
{
	if (!hasRect()) return;
	paintSelShadow(ctx);
	paintBorder(ctx, borderOutside);
	paintLabel(ctx);
}

void CutMask::paintBorderOverlay(ID2D1DeviceContext* ctx)
{
	if (!hasRect()) return;
	// 与 paint() 保持同样的绘制顺序：先线、再控点。
	// 长图阶段内容会盖住它们；只补线不补控点会让绿线从白色控点中间穿过去，
	// 从截图页切到长图时控点样式看起来就不对。
	// 标签不在这里重画：它在 paint() 里已经画过一次，长图空闲态再画一次会加深底色。
	if (showBorder) paintBorder(ctx);
	if (showHandles) paintHandles(ctx);
}

void CutMask::paintBorder(ID2D1DeviceContext* ctx, bool outside)
{
	if (!hasRect()) return;
	// 录制期的选框层只调 paintChrome/paintBorder，不走 makeLayout，这里兜一次。
	strokeWidth = 2.f * selectionDpi();
	// 描边贴着选区内沿画：线的外沿正好落在选区边界上，屏幕看到的框才和实际截到的像素一致。
	// 之前是沿边界向外扩半线宽再画，整条线落在选区外 1~2px，单击确认时就显得"框和结果差了一点"。
	const float half = strokeWidth * 0.5f;
	D2D1_RECT_F box{};
	if (outside) {
		// 录制中：整条线落在选区外侧（线的内沿刚好贴住边界），桌面复制把这一层也录进去时
		// 裁剪区域也不会包含描边 —— DXGI 桌面复制不认 WDA_EXCLUDEFROMCAPTURE。
		box = D2D1::RectF(maskRect.left - half, maskRect.top - half,
			maskRect.right + half, maskRect.bottom + half);
	}
	else {
		box = D2D1::RectF(maskRect.left + half, maskRect.top + half,
			maskRect.right - half, maskRect.bottom - half);
	}
	// 选区比线宽还小时内缩会画没，退回沿边界画
	if (box.right - box.left < 1.f || box.bottom - box.top < 1.f) box = maskRect;
	const float ww = box.right - box.left, hh = box.bottom - box.top;
	if (ww <= 0.f || hh <= 0.f) return;
	const float rad = effectiveRadiusPx(ww, hh);
	if (rad > 0.5f)
		ctx->DrawRoundedRectangle(D2D1::RoundedRect(box, rad, rad), brushBorder.Get(), strokeWidth);
	else
		ctx->DrawRectangle(box, brushBorder.Get(), strokeWidth);
}

void CutMask::paintHandles(ID2D1DeviceContext* ctx)
{
	if (!hasRect()) return;
	const float hs = handleLogical * selectionDpi() * 0.5f;
	// 控点必须压在描边线的中心上：paintBorder 是贴内沿画的（线中心在边界内半个线宽），
	// 直接拿 maskRect 边界放控点会整体偏出半个线宽，看起来“差一点点”。
	const float half = strokeWidth * 0.5f;
	D2D1_RECT_F box = D2D1::RectF(maskRect.left + half, maskRect.top + half,
		maskRect.right - half, maskRect.bottom - half);
	if (box.right - box.left < 1.f || box.bottom - box.top < 1.f) box = maskRect;
	const float cx = (box.left + box.right) * 0.5f;
	const float cy = (box.top + box.bottom) * 0.5f;
	const D2D1_POINT_2F pts[8] = {
		{ box.left, box.top }, { cx, box.top }, { box.right, box.top },
		{ box.right, cy }, { box.right, box.bottom }, { cx, box.bottom },
		{ box.left, box.bottom }, { box.left, cy },
	};
	for (auto& p : pts) {
		auto hr = D2D1::RectF(p.x - hs, p.y - hs, p.x + hs, p.y + hs);
		ctx->FillRectangle(hr, brushHandleFill.Get());
		ctx->DrawRectangle(hr, brushBorder.Get(), selectionDpi());
	}
}

void CutMask::paintLabel(ID2D1DeviceContext* ctx)
{
	if (hideLabel) return;
	// 换屏后字号的 layout 会被 makeLayout 作废；若这一帧没赶上重排，这里补建一次。
	if (std::fabs(selectionDpi() - labelDpi_) > 0.01f) makeLayout();
	if (!layoutPos || !layoutSize) return;
	const float padX = ToolbarTheme::infoPadX * selectionDpi();
	const float radius = ToolbarTheme::infoRadius * selectionDpi();
	ToolbarChrome::paintInfoBar(ctx, layoutRect, radius, brushInfoBg.Get());
	DWRITE_TEXT_METRICS pm{}, sm{};
	layoutPos->GetMetrics(&pm);
	layoutSize->GetMetrics(&sm);
	const float barH = layoutRect.bottom - layoutRect.top;
	const float posY = layoutRect.top + (barH - pm.height) * 0.5f;
	const float sizeY = layoutRect.top + (barH - sm.height) * 0.5f;
	ctx->DrawTextLayout({ layoutRect.left + padX, posY }, layoutPos.Get(), brushText.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
	ctx->DrawTextLayout({ sizeTextX_, sizeY }, layoutSize.Get(), brushText.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);

	// 信息栏里四个可点的数字区域：X / Y（"X:%d  Y:%d"）与宽 / 高（"%d×%d px"）。
	// 用文字布局自己的命中测试切分，比按字数估宽度准。
	auto textX = [](IDWriteTextLayout* lay, UINT32 i, FLOAT& outX) -> bool {
		if (!lay) return false;
		FLOAT y = 0.f;
		DWRITE_HIT_TEST_METRICS m{};
		return SUCCEEDED(lay->HitTestTextPosition(i, FALSE, &outX, &y, &m));
	};
	{
		const std::wstring sx = std::to_wstring((int)std::lround(maskRect.left));
		const std::wstring sy = std::to_wstring((int)std::lround(maskRect.top));
		const std::wstring sw = std::to_wstring((int)std::lround(maskRect.right - maskRect.left));
		const UINT32 idxX = 2;                                   // "X:" 之后
		const UINT32 idxY = idxX + (UINT32)sx.size() + 4;         // "  Y:" 之后
		const UINT32 idxMul = (UINT32)sw.size();                  // 宽的数字个数 = '×' 的下标

		FLOAT x0 = 0.f, x1 = 0.f, y0 = 0.f;
		if (textX(layoutPos.Get(), idxX, x0)
			&& textX(layoutPos.Get(), idxX + (UINT32)sx.size(), x1)
			&& textX(layoutPos.Get(), idxY, y0)) {
			const float ox = layoutRect.left + padX;
			posXEditRect_ = D2D1::RectF(ox + x0, posY, ox + x1, posY + pm.height);
			posYEditRect_ = D2D1::RectF(ox + y0, posY, ox + pm.width, posY + pm.height);
		}

		FLOAT mx = 0.f, hx = 0.f;
		if (textX(layoutSize.Get(), idxMul, mx) && textX(layoutSize.Get(), idxMul + 1, hx)) {
			sizeWEditRect_ = D2D1::RectF(sizeTextX_, sizeY, sizeTextX_ + mx, sizeY + sm.height);
			sizeHEditRect_ = D2D1::RectF(sizeTextX_ + hx, sizeY, sizeTextX_ + sm.width, sizeY + sm.height);
		}
	}

	// 编辑态：把当前字段擦掉，改画输入缓冲 + 光标
	if (numField_ != NumField::None) {
		D2D1_RECT_F r{};
		float textY = sizeY;
		bool isPos = false;
		switch (numField_) {
		case NumField::X: r = posXEditRect_; textY = posY; isPos = true; break;
		case NumField::Y: r = posYEditRect_; textY = posY; isPos = true; break;
		case NumField::Width: r = sizeWEditRect_; break;
		case NumField::Height: r = sizeHEditRect_; break;
		default: break;
		}
		(void)isPos;
		if (r.right > r.left) {
			ctx->FillRectangle(D2D1::RectF(r.left - 2.f, r.top, r.right + 2.f, r.bottom), brushInfoBg.Get());
			auto d2d = Ling::D2D::get();
			float caretX = r.left;
			if (d2d && !numBuf_.empty()) {
				auto lay = d2d->makeTextLayout(numBuf_, ToolbarTheme::infoFontSize * selectionDpi());
				if (lay) {
					ctx->DrawTextLayout({ r.left, textY }, lay.Get(), brushText.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
					DWRITE_TEXT_METRICS nm{};
					lay->GetMetrics(&nm);
					caretX = r.left + std::min(nm.width, r.right - r.left);
				}
			}
			brushIcon->SetColor(D2D1::ColorF(1.f, 1.f, 1.f, 0.9f));
			ctx->FillRectangle(D2D1::RectF(caretX + 1.f, r.top + 1.f, caretX + 2.f, r.bottom - 1.f), brushIcon.Get());
		}
	}
	if (splitterRect.right > splitterRect.left) {
		brushIcon->SetColor(D2D1::ColorF(1.f, 1.f, 1.f, 0.28f));
		ctx->FillRectangle(splitterRect, brushIcon.Get());
	}
	paintInfoIcons(ctx);
}

bool CutMask::applyExportEffects(std::vector<BYTE>& pixels, int& cw, int& ch,
	ImageTransform::PixelRect* exportedContent) const
{
	if (cw <= 0 || ch <= 0 || pixels.empty()) return false;
	if (exportedContent) *exportedContent = { 0, 0, cw, ch, 0.f };
	if (selRadius_ <= 0.f && selShadowW_ <= 0) return true;

	auto d2d = Ling::D2D::get();
	auto ctx = d2d->deviceContext.Get();
	const int pad = ShadowBlur::padding(selShadowW_);
	const int outW = cw + pad * 2;
	const int outH = ch + pad * 2;
	// 与预览/描边完全同一口径：逻辑半径按选区 DPI 换成物理像素，再按底图短边夹紧。
	const float rad = effectiveRadiusPx((float)cw, (float)ch);
	const int contentRight = pad + cw;
	const int contentBottom = pad + ch;

	D2D1_BITMAP_PROPERTIES1 srcProp{
		.pixelFormat{ DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED },
		.dpiX{ 96.f }, .dpiY{ 96.f },
		.bitmapOptions{ D2D1_BITMAP_OPTIONS_NONE }
	};
	ComPtr<ID2D1Bitmap1> srcBmp;
	if (FAILED(ctx->CreateBitmap(D2D1::SizeU((UINT32)cw, (UINT32)ch), pixels.data(), (UINT32)cw * 4, &srcProp, srcBmp.GetAddressOf())))
		return false;

	D2D1_BITMAP_PROPERTIES1 tgtProp{
		.pixelFormat{ DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED },
		.dpiX{ 96.f }, .dpiY{ 96.f },
		.bitmapOptions{ D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW }
	};
	// TARGET | CANNOT_DRAW 不能 Map；用中间 TARGET 再 Copy 到 CPU 位图
	tgtProp.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET;
	ComPtr<ID2D1Bitmap1> tgtBmp;
	if (FAILED(ctx->CreateBitmap(D2D1::SizeU((UINT32)outW, (UINT32)outH), nullptr, 0, &tgtProp, tgtBmp.GetAddressOf())))
		return false;

	ComPtr<ID2D1Image> oldTarget;
	ctx->GetTarget(oldTarget.GetAddressOf());
	ctx->SetTarget(tgtBmp.Get());
	ctx->BeginDraw();
	ctx->Clear(D2D1::ColorF(0.f, 0.f, 0.f, 0.f));

	const D2D1_RECT_F hole{
		(float)pad, (float)pad, (float)(pad + cw), (float)(pad + ch)
	};

	if (selShadowW_ > 0) {
		// 与选区预览同一套连续柔化算法，不再叠 10 圈细描边。
		// 宽度参数仍沿用 0–64 / 默认 10；pad=2×宽度给渐变尾部留下透明余量。
		Ling::Color base(selShadowColor_);
		const float dy = ShadowBlur::offsetY(selShadowW_);
		auto shadow = ShadowBlur::make((int)cw, (int)ch, pad, rad, dy, selShadowW_,
			base.r, base.g, base.b, base.a);
		ComPtr<ID2D1Bitmap1> shadowBmp;
		if (!shadow.bgra.empty()) {
			D2D1_BITMAP_PROPERTIES1 shadowProps = srcProp;
			shadowProps.bitmapOptions = D2D1_BITMAP_OPTIONS_NONE;
			ctx->CreateBitmap(D2D1::SizeU((UINT32)shadow.width, (UINT32)shadow.height),
				shadow.bgra.data(), (UINT32)shadow.width * 4u, &shadowProps, shadowBmp.GetAddressOf());
		}
		if (shadowBmp)
			ctx->DrawBitmap(shadowBmp.Get(), D2D1::RectF(0.f, 0.f, (float)outW, (float)outH));
	}

	if (rad > 0.5f) {
		ComPtr<ID2D1RoundedRectangleGeometry> clipR;
		d2d->d2dFactory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(hole, rad, rad), clipR.GetAddressOf());
		ctx->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clipR.Get()), nullptr);
		ctx->DrawBitmap(srcBmp.Get(), hole);
		ctx->PopLayer();
	}
	else {
		ctx->DrawBitmap(srcBmp.Get(), hole);
	}

	ctx->EndDraw();
	ctx->SetTarget(oldTarget.Get());

	D2D1_BITMAP_PROPERTIES1 cpuProp{
		.pixelFormat{ DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED },
		.dpiX{ 96.f }, .dpiY{ 96.f },
		.bitmapOptions{ D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW }
	};
	ComPtr<ID2D1Bitmap1> cpuBmp;
	if (FAILED(ctx->CreateBitmap(D2D1::SizeU((UINT32)outW, (UINT32)outH), nullptr, 0, &cpuProp, cpuBmp.GetAddressOf())))
		return false;
	if (FAILED(cpuBmp->CopyFromBitmap(nullptr, tgtBmp.Get(), nullptr))) return false;
	D2D1_MAPPED_RECT mapped{};
	if (FAILED(cpuBmp->Map(D2D1_MAP_OPTIONS_READ, &mapped))) return false;
	pixels.resize((size_t)outW * outH * 4);
	for (int row = 0; row < outH; ++row) {
		CopyMemory(pixels.data() + (size_t)row * outW * 4,
			mapped.bits + (size_t)row * mapped.pitch, (size_t)outW * 4);
	}
	cpuBmp->Unmap();
	cw = outW;
	ch = outH;
	if (exportedContent)
		*exportedContent = { pad, pad, contentRight, contentBottom, rad,
			selShadowW_, selShadowColor_ };
	return true;
}
