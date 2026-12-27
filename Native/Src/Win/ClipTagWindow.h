#pragma once
#include <include/Ling.h>
#include <d2d1_1.h>
#include <dwrite_3.h>
#include <functional>
#include <string>
#include <utility>
#include <vector>
#include <windows.h>

// 剪切板「分类与标签」编辑窗。
//
// 为什么单独开一个窗口：标签越攒越多以后，弹窗比 360×520 的面板高，画在面板里
// 必然被客户区裁掉（标题 / 确定按钮看不到）。所以这里和悬停提示一样做成独立
// 置顶小窗，**正对面板居中、限制在面板范围内**（z 序压过面板，视觉上就是面板里
// 的一层弹窗）：窗口高度不超过面板，标签多到放不下时中间的标签区自己滚动，
// 底部的输入框与取消 / 确定始终可见。
//
// 交互：
//   · 点分类胶囊 / 标签胶囊 = 加/减到条目；点已选标签胶囊 = 去掉；
//   · 输入框里打字 + 回车 / 点确定 = 提交当前词并保存；Esc / 点取消 = 丢弃；
//   · 点到窗口外面（含面板本身）由宿主收起，等同取消；
//   · 打开时激活本窗口（输入法要靠真实焦点），关闭后把焦点还给打开前的窗口。
class ClipTagWindow : public Ling::WinBase
{
public:
	// owner：剪切板面板，用作 owner 窗口（始终压在面板之上，不进 Alt+Tab）。
	ClipTagWindow(HWND owner, float ownerDpi);
	~ClipTagWindow();

	bool isOpen() const { return open_; }
	HWND window() const { return hwnd; }

	// selected：条目当前标签；categories：自定义分类；pool / counts：跨条目收集到的
	// 全部标签与条数；panelRect：面板的屏幕矩形（用来把本窗口居中叠在面板上）。
	void openEditor(const std::vector<std::wstring>& selected,
		const std::vector<std::wstring>& categories,
		const std::vector<std::wstring>& pool,
		const std::vector<int>& counts,
		const RECT& panelRect,
		std::function<void(const std::vector<std::wstring>&)> onSave,
		std::function<void()> onClosed);

	// save=true：草稿写回（回调 onSave）；false：丢弃。restoreFocus：焦点还给打开前的窗口。
	void closeEditor(bool save, bool restoreFocus = true);
	// 主题切换：更新窗口里常驻的输入框颜色并重绘（自绘部分每帧读 SettingTheme）。
	void refreshTheme();
	// 在 closeEditor 真正切换焦点之前调用一次：宿主用它给面板加一个短暂的
	// onBlur 豁免，避免「关弹窗」把面板本身也一起关掉。
	void setOnBeforeClose(std::function<void()> cb) { onBeforeClose_ = std::move(cb); }

protected:
	void onCreated() override;
	void layout() override;

private:
	struct ChipRect
	{
		std::wstring name;
		D2D1_RECT_F rect{};   // 物理像素；标签区 / 分类区是「内容坐标系」（y 从 0 起）
	};

	// —— 绘制 ——
	bool EnsureFormats();
	void PaintEditor();
	float TextWidth(const std::wstring& text, IDWriteTextFormat* format);
	void DrawTextInRect(ID2D1DeviceContext* ctx, const std::wstring& text,
		IDWriteTextFormat* format, const D2D1_RECT_F& rect, ID2D1Brush* brush,
		DWRITE_TEXT_ALIGNMENT align, DWRITE_PARAGRAPH_ALIGNMENT paraAlign);
	D2D1_RECT_F BodyRect(const D2D1_RECT_F& contentRect) const;

	// —— 布局 / 数据 ——
	void LayoutEditor();
	void PlaceOverPanel();
	void ToggleTag(const std::wstring& name);
	bool IsCategoryTag(const std::wstring& name) const;
	void CommitDraft();
	bool ImeComposing() const;

	// —— 命中 ——
	int ChipAt(POINT pos, bool fieldChips) const;
	int BodyChipAt(POINT pos, bool categories) const;
	int ButtonAt(POINT pos) const;   // 0 无 / 1 取消 / 2 确定

private:
	Ling::Canvas* canvas_{ nullptr };
	Ling::TextBox* edit_{ nullptr };

	std::vector<std::wstring> selected_;     // 草稿标签
	std::vector<std::wstring> categories_;   // 自定义分类（可点选）
	std::vector<std::wstring> pool_;         // 全部标签
	std::vector<int> poolCounts_;

	std::function<void(const std::vector<std::wstring>&)> onSave_;
	std::function<void()> onClosed_;
	std::function<void()> onBeforeClose_;

	RECT panelRect_{};
	HWND prevForeground_{ nullptr };
	bool activated_{ false };
	bool open_{ false };
	bool closing_{ false };

	// 几何（物理像素，客户端坐标）
	float bodyContentH_{ 0.f };
	float bodyScroll_{ 0.f };
	D2D1_RECT_F bodyViewport_{};
	std::vector<ChipRect> catChips_;
	std::vector<ChipRect> poolChips_;
	std::vector<ChipRect> fieldChips_;
	D2D1_RECT_F catLabelRect_{};
	D2D1_RECT_F tagLabelRect_{};
	D2D1_RECT_F fieldRect_{};
	D2D1_RECT_F editRect_{};
	D2D1_RECT_F cancelRect_{};
	D2D1_RECT_F saveRect_{};
	int hoverCat_{ -1 };
	int hoverPool_{ -1 };
	int hoverField_{ -1 };
	int hoverButton_{ 0 };

	Microsoft::WRL::ComPtr<IDWriteTextFormat> titleFormat_;
	Microsoft::WRL::ComPtr<IDWriteTextFormat> chipFormat_;
	Microsoft::WRL::ComPtr<IDWriteTextFormat> metaFormat_;
	float formatScale_{ 0.f };
};
