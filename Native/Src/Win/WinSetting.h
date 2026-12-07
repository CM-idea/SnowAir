#pragma once
#include <include/Ling.h>
#include <memory>

namespace SettingUi { class HoverTip; }   // SettingWidgets.h：设置项「?」的停悬气泡
class WinSettingHotkeys;
class WinSettingSystemKeys;
class WinSettingQuickTranslate;
class WinSettingHistory;
class WinSettingPlugins;
class WinSettingAppearance;
class WinSettingFeatures;
class WinSettingAbout;

class WinSetting :public Ling::WinBase
{
public:
	static constexpr uint64_t kTag = 1ull << 1;
	virtual uint64_t typeMask() const override { return kTag | Ling::WinBase::kTag; }
	~WinSetting();
	static void init();
	// 打开设置中心并切到指定菜单页（0 全局热键 / 1 快捷翻译 / 2 系统按键 / 3 外观 / 4 功能 / 5 截图历史 / 6 插件 / 7 关于）
	static void init(int pageIndex);
	static void dispose();
	// 全局快捷键用：已在该页且在前台就关掉，否则打开/切到该页并抢前台
	static void toggle();
	static void togglePage(int pageIndex);
	// 按「停用截图历史」开关同步侧栏「截图历史」菜单显隐（设置里切换后立即生效）
	static void applyHistoryMenuVisibility();
	// 当前内容区在窗口客户区中的矩形；设置页模态遮罩用它精确覆盖内容区。
	static D2D1_RECT_F modalContentRect();
	// 内容卡片的节点：页内 Content 模态直接挂在它下面（随卡片布局/裁剪）。
	static Ling::Node* modalContentHost();
private:
	WinSetting();
	void initMenuItems(Ling::Node* menuBox);
	void onCreated() override;
	void onMenuItemClick(Ling::Button* menu);
	void loadPage(int index);   // 按 index 构建对应的子页面 Node 到 content
	// 导航点击专用：投递到调度队列，等本次鼠标事件派发结束再销毁旧页
	void scheduleLoadPage(int index);
	void showPage(int index);   // 切到指定页（已打开时也生效）
	void bringToForeground();   // 打开时切前台并获得焦点（不置顶）
	// 设置页被使用时压在贴图 / 贴屏之上（失焦退回普通层）；只影响设置页自己的 z 序
	void applyPinAwareTopmost(bool on);
	LRESULT onHitTest(const POINT pos) override;
private:
	std::vector<Ling::Button*> menus;
	unsigned long long uid{ 0 };   // 实例代号：延迟析构回调据此判断是否已被新实例取代
	int menuIndex{ 0 };
	int pendingPage{ -1 };       // 待切换的页（scheduleLoadPage 排队用）
	bool pageQueued{ false };    // 是否已有一次切页在队列中
	Ling::Node* content{ nullptr };            // 子页挂接点（contentScroll->content 的唯一子节点）
	Ling::ScrollerBox* contentScroll{ nullptr }; // 卡片内层整页滚动容器（contentScroll->content 负责 padding）
	Ling::Node* cardNode{ nullptr };           // 白色内容卡片（视口容器）；快捷翻译页直接挂这
	std::unique_ptr<SettingUi::HoverTip> helpTip_;   // 设置项旁的「?」说明气泡（需宿主 hwnd，故在 onCreated 里建）

	// 子页实例（切换时自动销毁旧页）—— 各子页继承 Ling::Node，作为 content 的唯一子节点
	WinSettingHotkeys*        pageHotkeys{ nullptr };
	WinSettingSystemKeys*     pageSysKeys{ nullptr };
	WinSettingQuickTranslate* pageQuick{ nullptr };
	WinSettingHistory*        pageHistory{ nullptr };
	WinSettingPlugins*        pagePlugins{ nullptr };
	WinSettingAppearance*     pageAppearance{ nullptr };
	WinSettingFeatures*       pageFeatures{ nullptr };
	WinSettingAbout*          pageAbout{ nullptr };
};
