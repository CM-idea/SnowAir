#pragma once
#include <windows.h>
#include <commctrl.h>
#include <functional>
#include <utility>

// 置顶守护：让「置顶」成为窗口自身的不变量，而不是建窗时设一次的属性。
//
// 贴图 / 贴屏只在 createNativeWindow(WS_EX_TOPMOST) 里设过一次置顶；系统壳层
// （DWM 重建、会话切换、explorer 重启）或第三方窗口管理器可能把它清掉，窗口就会沉到后面，
// 而菜单里的「置顶」勾选读的是程序里的 bool，看起来像设置没生效。
//
// WS_EX_TOPMOST 就是 z 序里的置顶带，移出它的路径只有两条，且都会先经过窗口：
//   SetWindowPos → WM_WINDOWPOSCHANGING；SetWindowLong(GWL_EXSTYLE) → WM_STYLECHANGED。
// 在这两处把请求改回去即可，不需要定时器或显示 / 会话事件订阅。
//
// 用本项目已有的 SetWindowSubclass（与窗口同生共死）：WM_NCDESTROY 里摘钩并释放状态。
namespace TopMostGuard {
	// 与截图 / 贴图的子类 id、定时器 id 都不冲突（WinCap 用的是 1）
	constexpr UINT_PTR kSubclassId = 0x5A71;

	struct State {
		// 现在是否要求置顶：用户手动「取消置顶」后返回 false，守护自动让路
		std::function<bool()> want;
		// 刚拦下了一次降级（可选）：压在它上面的独立置顶窗（如贴图的识别浮层）要在下一拍自己抬回来
		std::function<void()> reasserted;
	};

	inline LRESULT CALLBACK subclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
		UINT_PTR id, DWORD_PTR ref)
	{
		auto* state = reinterpret_cast<State*>(ref);
		if (state) {
			if (msg == WM_WINDOWPOSCHANGING) {
				auto* pos = reinterpret_cast<WINDOWPOS*>(lParam);
				if (pos && (pos->flags & SWP_NOZORDER) == 0 && state->want && state->want()) {
					const HWND after = pos->hwndInsertAfter;
					// HWND_TOPMOST：本来就往置顶带放；HWND_TOP：落在整个 z 序最前，也在置顶带顶部。
					// 以另一个置顶窗为锚点只是置顶带内部换序（贴图 ↔ 识别浮层 / 工具栏），也放行 ——
					// 不能一律改成 HWND_TOPMOST，否则贴图每次一动就把同属置顶层的浮层挤下去。
					const bool keepsBand =
						after == HWND_TOPMOST || after == HWND_TOP ||
						(after != HWND_BOTTOM && after != HWND_NOTOPMOST &&
							(GetWindowLongPtrW(after, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0);
					if (!keepsBand) {
						pos->hwndInsertAfter = HWND_TOPMOST;
						pos->flags &= ~SWP_NOZORDER;
						if (state->reasserted) state->reasserted();
					}
				}
			}
			else if (msg == WM_STYLECHANGED) {
				// 有人绕过 SetWindowPos、直接改写扩展样式把置顶位抹掉了（跨进程 SetWindowLong 也走这里）
				if ((int)wParam == GWL_EXSTYLE && state->want && state->want() &&
					(GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
					SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
						SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
					if (state->reasserted) state->reasserted();
				}
			}
			else if (msg == WM_NCDESTROY) {
				RemoveWindowSubclass(hwnd, subclassProc, id);
				delete state;
				return DefSubclassProc(hwnd, msg, wParam, lParam);
			}
		}
		return DefSubclassProc(hwnd, msg, wParam, lParam);
	}

	inline void detach(HWND hwnd)
	{
		if (!hwnd) return;
		DWORD_PTR ref = 0;
		if (GetWindowSubclass(hwnd, subclassProc, kSubclassId, &ref)) {
			RemoveWindowSubclass(hwnd, subclassProc, kSubclassId);
			delete reinterpret_cast<State*>(ref);
		}
	}

	// 装上守护。want / reasserted 活到窗口销毁为止，调用方保证它们捕获的对象比窗口活得久。
	inline bool attach(HWND hwnd, State state)
	{
		if (!hwnd) return false;
		detach(hwnd);   // 同一窗口只留一份状态
		auto* heap = new State(std::move(state));
		if (!SetWindowSubclass(hwnd, subclassProc, kSubclassId, reinterpret_cast<DWORD_PTR>(heap))) {
			delete heap;
			return false;
		}
		return true;
	}
}
