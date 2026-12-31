# SnowAir Native — 架构速查（ARCHITECTURE）

> 本文档用于快速建立对项目结构的认知，涵盖核心机制与关键文件位置。改动代码前先读本节，再读具体文件。

## 1. 技术栈

- C++20 + Ling GUI 框架（`Native/deps/Ling`）
- Ling 基于 Windows Composition（`windows.ui.composition`）与 Yoga 布局
- 渲染管线：Direct2D

## 2. Ling 框架关键行为

### WinBase（窗口基类）

- 源文件：`deps/Ling/include/WinBase.h`、`deps/Ling/src/WinBase.cpp`
- `body` 是窗口根节点，尺寸由窗口物理像素决定
- `createNativeWindow(DWORD exStyle = NULL, DWORD style = WS_POPUP | WS_MAXIMIZEBOX | WS_MINIMIZEBOX)`
  - 创建窗口后立即执行 `body = new Node(this); winTarget.Root(body->visual); onCreated(); layout();`
  - 因此 `body` 在 `onCreated` 中已可用，可直接构建 UI
- `setPosition(int x, int y)`：接收屏幕坐标，内部 `SetWindowPos` 到屏幕坐标
- `setSize(float w, float h)`：内部 `w *= dpi; h *= dpi`（物理像素）
- `sizeChange()`：更新 w/h 后调用 `layout()`
- `x/y/w/h` 均为物理像素，坐标转换用 `ClientToScreen(win->hwnd, &pt)`

### Node（UI 节点基类）

- 源文件：`deps/Ling/include/Node.h`、`deps/Ling/src/Node.cpp`
- 持有 Yoga 节点、子节点列表与 `win` 指针
- `layout()`：`x/y` 累加祖先坐标，得到相对窗口的可见逻辑像素
- `setChild()`：把子节点挂到当前节点，注意与 `makeChild` 的区别
- `isPosIn()`：沿 parent 链累加祖先 ScrollerBox 的 `scrollY` 后判断命中

### ScrollerBox（滚动容器）

- 源文件：`deps/Ling/include/ScrollerBox.h`、`deps/Ling/src/ScrollerBox.cpp`
- `scrollY` 为物理像素滚动偏移
- 滚动只平移 content 视觉偏移：`content->visual.Offset({ 0.f, -scrollY, 0.f })`，不改变子节点布局坐标
- `getMaxScrollY()` 返回 `content->h - h`
- 构造时设置 `YGNodeStyleSetMinHeight(node, 0.f)` 与 `YGNodeStyleSetFlexShrink(node, 1.f)`

### Yoga 布局注意事项

- flex 子项默认 `min-width/min-height: auto`（min-content），会锁死最小尺寸
- 解除方式：`YGNodeStyleSetMinHeight(node, 0.f)`、`YGNodeStyleSetMinWidth(node, 0.f)`、`YGNodeSetMinContentHeight(node, 0.f)`

## 3. WinSetting 主框架（源：Src\Win\WinSetting.cpp）

- 主窗口结构：`body`(Row) → `sideNav` + `rightArea` → `card` → `contentScroll`(ScrollerBox) → `content`
- 关键代码：

```cpp
auto contentScroll = card->makeChild<Ling::ScrollerBox>();
contentScroll->setFlexGrow(1.0);
contentScroll->setHeightPercent(100.f);
YGNodeStyleSetMinWidth(contentScroll->node, 0.f);
contentScroll->content->setFlexDirection(Ling::FlexDirection::Column);
contentScroll->content->setPadding(...);
contentScroll->content->setMinHeightPercent(100.f);  // 内容不足时撑满卡片可视高度
content = contentScroll->makeChild<Ling::Node>();
content->setWidthPercent(100.f);
content->setFlexGrow(1.f);
content->setFlexDirection(Ling::FlexDirection::Column);
```

- `makeFullFill` 辅助函数：解除 flex 项目默认 min 下限，用于撑满父容器：

```cpp
auto makeFullFill = [](Ling::Node* n) {
    n->setWidthPercent(100.f);
    n->setFlexGrow(1.0);
    n->setFlexShrink(1.0);
    YGNodeStyleSetMinHeight(n->node, 0.f);
    YGNodeStyleSetMinWidth(n->node, 0.f);
    n->setFlexDirection(Ling::FlexDirection::Column);
};
```

- 子页加载：`loadPage` switch，例如 `case 1: pageQuick = new WinSettingQuickTranslate(this); adopt(pageQuick); makeFullFill(pageQuick);`

## 4. SettingUi 浮层机制（源：Src\Win\SettingWidgets.h / .cpp）

下拉与浮层统一由独立 `WS_POPUP` 顶层窗口承载。挂到宿主 `body` 下的浮层会被窗口客户区裁剪，无法超出界面或完整展示选项。

### SettingUi::Popup

- 派生自 `Ling::WinBase`，构造 `Popup(WinBase* host, float pw, float totalH)`，`dpi` 取自宿主
- 创建窗口：`createNativeWindow(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, WS_POPUP)`
- `onCreated()`：`body` 下建 `listBox = body->makeChild<ScrollerBox>()`，以 Absolute 铺满窗口客户区
- `box()`：返回内容容器 `ScrollerBox*`
- `setAnchor(Button* a)`：指定锚定按钮
- `place()`：定位到锚定按钮正下方；沿 anchor 的 parent 链累加祖先 `ScrollerBox` 的 `scrollY`，再经 `ClientToScreen(host->hwnd, &pt)` 转为屏幕坐标后 `setPosition(x, y)`
- `open()`：依次 `setSize → place → show`，随后订阅宿主 `onMouseDown`（点外部关闭）与 `onMouseWheel`（滚动重定位），最后 `refresh()`
- `onDismiss`：`std::function<void()>` 点外关闭回调；全局 `gPopup` 指向 `destroyPopup`，页面成员弹层用于重置对应 `unique_ptr`
- `hostWindow()`：返回宿主，供 `closePopup(host)` 判断归属
- 生命周期：`WinBase` 析构不销毁 HWND，`~Popup()` 内必须 `removeHostHooks()`，并在 `hwnd` 有效时 `close()`，否则会残留幽灵窗口。持有者是全局 `gPopup` 或页面成员 `unique_ptr`
- 基类 `onDestroy` 是 `winrt::event`（非虚函数），不要在 `Popup` 中声明同名成员函数，否则会遮蔽基类 event

### 关键状态（SettingWidgets.cpp）

```cpp
std::unique_ptr<SettingUi::Popup> gPopup;            // 全局互斥浮层（bindPopup 用）
void destroyPopup() { if (gPopup) gPopup.reset(); }  // 析构内自动 close(HWND) 并移除宿主钩子
```

### bindPopup()

- 创建下拉浮层：`gPopup = std::make_unique<SettingUi::Popup>(w, pw, totalH)`，配置 itemH / totalH / 配色 / 选项按钮
- 点选项 → 执行 `onChange` / `setValue` 后 `destroyPopup()`
- `gPopup->setAnchor(btn); gPopup->onDismiss = []{ destroyPopup(); }; gPopup->open();`

### 其他接口

- `closePopup(WinBase* win)`：`if (!win || (gPopup && gPopup->hostWindow()==win)) destroyPopup();`
- `hasPopup()`：`return gPopup != nullptr;`
- `selectDdl()` 调用 `bindPopup`；`selectRow()` 设置 `dropdownWidth(160)`

## 5. 独立弹窗（源：Src\Tool）

### ToolNestedPanel（ToolNestedPanel.h / .cpp）

- 派生自 `Ling::WinBase`，独立顶层窗口：

```cpp
ToolNestedPanel::ToolNestedPanel(ToolSub* owner) : Ling::WinBase(), owner(owner)
{
    dpi = owner->dpi;
    createNativeWindow(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, WS_POPUP);
}
```

- `place()`：用 `owner->x/y`（窗口物理坐标）与锚点节点坐标计算屏幕位置
- `finishOpen()`：

```cpp
void ToolNestedPanel::finishOpen(const RECT& workArea, Ling::Button* anchor, float logicW, float logicH)
{
    if (logicH <= 0.f) logicH = btnSize + marginTop + ToolbarTheme::shadowPad;
    setSize(logicW, logicH);
    anchorBtn = anchor;
    workArea_ = workArea;
    open_ = true;
    place(workArea, anchor);
    show();
    refresh();
}
```

### ToolPicker（ToolPicker.cpp）— 坐标转换

- 锚点节点坐标 → 屏幕坐标：

```cpp
POINT center{ (LONG)(anchor->x + anchor->w * 0.5f), (LONG)(anchor->y + anchor->h * 0.5f) };
ClientToScreen(toolbar->hwnd, &center);
RECT tb{ toolbar->x, toolbar->y, toolbar->x + (LONG)toolbar->w, toolbar->y + (LONG)toolbar->h };
const RECT wa = ToolbarChrome::workAreaNear(tb);
```

## 6. 快捷翻译对话框（源：Src\Win\WinSettingQuickTranslate.cpp）

翻译引擎：微软 / 谷歌 / Yandex / 有道 / 哔哩哔哩 Index-Translate（B站官方免费公网 API）/ 离线（Bergamot）。

- `WinSettingQuickTranslate` 构造 → `host`（flexGrow=1, flexShrink=1, `YGNodeStyleSetMinHeight(0.f)` + `YGNodeSetMinContentHeight(0.f)`）→ `buildTranslateTab(host)`
- `buildTranslateTab` 主面板布局：`panel`（flexGrow=1, flexShrink=1, Column）→ `topBar`(ctrlH=32) + `msgWrap`（flexGrow=1, flexShrink=1, 解除 min 下限）+ `inputArea`
- `inputArea`：

```cpp
auto inputArea = panel->makeChild<Ling::Node>();
inputArea->setFlexDirection(Ling::FlexDirection::Column);
inputArea->setWidthPercent(100.f);
inputArea->setPadding(0.f, 8.f, 0.f, 0.f);
```

- 输入框结构：`inputArea` → `inputBox`（圆角容器，padding 10,8,8,8）→ `input`(TextBox, height=48→86) + `toolRow`（源语言 / 互换 / 目标语言 / 翻译按钮，marginTop=6）
- `showOptionsBox()`：页内语言下拉，`std::make_unique<SettingUi::Popup>(win, 170.f, boxH)` 独立窗口，锚定触发按钮
- `hideOptionsBox()`：`optionsPopup.reset()`（析构内自动 `close(HWND)` 并移除宿主事件钩子）
- `host` / `panel` / `msgWrap` / `inputArea` 均解除默认 min 下限（`YGNodeStyleSetMinHeight(no, 0.f)` + `YGNodeSetMinContentHeight(no, 0.f)`），窗口缩小时面板可正常收缩，输入区始终贴底完整可见
- 翻译历史存于 `Setting` 工具键 `quickTranslate/history`
## 7. 使用范围（关键文件）

`bindPopup` / `closePopup` / `hasPopup` 的使用文件：

- `WinSettingQuickTranslate.cpp` / `.h`（`optionsPopup`）
- `WinSettingAppearance.cpp` / `.h`（`selectPopup` / `tbColorPopup`）
- `WinSettingFeatures.cpp`（析构中调用 `SettingUi::closePopup(win)`）
- `SettingWidgets.h` / `.cpp`（定义 `Popup` / `bindPopup` / `closePopup` / `hasPopup`）

## 8. 启动行为与截图触发

源码位置：`Src\main.cpp`、`Src\App.cpp`、`Src\Tray.cpp`、`Src\Setting.cpp::initShortcutKeys()`。

程序启动只挂托盘图标待命，不创建窗口，也不初始化图形设备。

| 触发方式 | 行为 | 位置 |
|---|---|---|
| 直接运行 exe（无参数） | 仅托盘待命，同时 `Update::checkLater()` | `App::App()` |
| `--auto-start`（开机自启）/ 升级后重启 / `--enter=tray` | 同上，仅托盘待命 | `App::App()` |
| `--enter=pin\|long\|video\|ocr` | 直接进入对应模式（`WinCap::init()` → `enterByArg()`）；该参数**一次性**，只作用于进程内第一个会话，取走后 F1 / 托盘截图恢复普通截图 | `App::App()` / `WinCap::init()` / `WinCap::enterByArg()` |
| `--enter=demo`（别名 `canvas`） | 直接进入演示画布：`WinCap::init()` 识别到该值后改按 `StartMode::Demo` 建会话（实时桌面、无框选、不抓静帧），值不透传给 `enterByArg()`；同样一次性 | `App::App()` / `WinCap::init()` |
| `--enter=edit`（别名 `image`） | 直接打开图片编辑窗口（`WinImageEdit::init()`），与托盘「图片编辑」同一入口；不进入截图会话，参数取走后清掉 | `App::App()` |
| `--auto-quit=true` | 立即进入截图、截完即退（脚本 / 命令行用） | `App::App()` / `WinCap`、`WinPin` |
| 托盘图标**左键单击** | 按设置 `Setting::getTrayClickAction()`：0 截图 / 1 打开设置 / 2 无操作 | `Tray::Tray()` |
| 托盘图标**右键** | 弹出菜单：截图 / 截取全屏 / 屏幕录制 / 演示画布 / 快捷翻译 / 截图历史 / 打开目录 / 设置 / 退出（见第 9 节） | `Tray::onTrayRightClick()` |
| 全局热键（默认 `F1`） | 进入截图 | `Setting::initShortcutKeys()` |
| **再次运行 exe**（已有实例在托盘） | 打开设置中心（`WinSetting::init()`） | `Setting::initShortcutKeys()` 的 `onSecondInstance` |

- `main.cpp` 不调用 `WinSetting::init()`：启动时不弹设置窗口，设置中心由托盘左键（设置为「打开设置」时）、托盘右键菜单或再次运行 exe 打开
- `WinCap::init()` 与 `WinSetting::init()` 都是幂等的，重复触发不会开出两份窗口

### 开机自启（`Setting::setAutoStart()`）

| 场景 | 登记方式 |
|---|---|
| 普通自启 / 内置 Administrator | `HKCU\...\Run` 的 `SnowAir` 值，WinAPI 直写，值为 `"<exe>" --auto-start` |
| 开了「以管理员身份运行」 | 计划任务 `SnowAir`（登录触发 + 最高权限）；Run 键给不了提权启动 |

- 两者互斥：先删 Run 值与同名任务，只登记一种；启动时 `takeOverAutoStart()` 按 `autoStartExe` 重登记
- 计划任务用 XML + `schtasks /Create /XML`：`<Command>` 不过命令行解析（`/TR` 遇带空格路径会静默失败），并写死 `ExecutionTimeLimit=PT0S` 与电池两项 `false`（默认 3 天被杀、不插电不启动）
- schtasks 用 `CreateProcessW` 直起，不经 `cmd.exe`；注册表不用 `reg add`（薄壳，多一层转义与代码页）

## 9. 托盘右键菜单（源：Src\Tray.cpp）

菜单项顺序固定：**截图 / 截取全屏 / 屏幕录制 / 演示画布 ┊ 快捷翻译 ┊ 截图历史 / 打开目录 ┊ 设置 / 退出**（`kMenuRows[]`，文案在语言文件 `tray.*`）

| 菜单项 | 行为 | 入口 |
|---|---|---|
| 截图 | 进截图态（悬停找元素 → 框选 → 截图工具栏） | `WinCap::init()` |
| 截取全屏 | 静默整屏抓图：存 `图片\SnowAir\<全屏模板>.png` → 剪贴板（勾选「以文件形式复制」则复制文件）→ 记录一条历史 | `App::captureFullScreenSilent()` |
| 屏幕录制 | 进入截图态（找元素 → 框选），框完直接切换为录屏工具栏 | `WinCap::beginRecordPick()`（内部 `pendingRecord`，在 `WinCap::onUp` 的 Select→Adjust 分支生效） |
| 演示画布 | 整屏作为画布：选区自动铺满，并按「功能设置 → 演示 → 默认工具」选好画笔（0 渐隐画笔 / 1 画笔 / 2 无） | `WinCap::beginDemoCanvas()`（`selectFullScreenRect()` + `startAnnotate(L"pen")`） |
| 快捷翻译 / 截图历史 / 设置 | 打开设置中心并切到对应页（1 / 2 / 0） | `WinSetting::init(pageIndex)` / `WinSetting::showPage()` |
| 打开目录 | 打开 `图片\SnowAir` | `Util::outputDir()` + `ShellExecute` |
| 退出 | 退出程序 | `Ling::App::quit(0)` |

实现要点：

- 观感完全跟随系统菜单：自绘（`MF_OWNERDRAW` + `WM_MEASUREITEM` / `WM_DRAWITEM`）只控制整体宽度 180（`kMenuW`，itemWidth = 180 − 系统菜单窗自带的 20）与文字左内缩（`kItemPadX` 10）。行高取 `GetSystemMetrics(SM_CYMENU)`，配色取 `GetSysColor(COLOR_MENU / MENUTEXT / HIGHLIGHT / HIGHLIGHTTEXT / 3DSHADOW)`，高亮为整行实心，分割线为 1px 系统色线
- 菜单宿主是自己的隐藏顶层窗口（类名 `SnowAirTrayMenuOwner`，`ensureMenuOwner()`）：Ling 的消息窗口是 message-only，跨进程不可枚举，不适合作为菜单宿主；`WM_MEASUREITEM` / `WM_DRAWITEM` 都由它接收
- 尺寸通过 `AppendMenu(..., (LPCWSTR)&MEASUREITEMSTRUCT)` 直接给出，`WM_MEASUREITEM` 分支仅作兜底。`g_measures` 必须先 `reserve`，指针需存活到菜单销毁。勾选列用 `MNS_NOCHECK` 去掉，底色用 `SetMenuInfo(MIM_BACKGROUND)`
- 右键在抬起时弹出菜单，按下即弹会被同一次抬键点掉
- 不使用 `AttachThreadInput` 抢前台：把本进程输入队列挂到光标下窗口（如 explorer）所在线程后，菜单开启期间任务栏无法点击。当前只做 `SetForegroundWindow`（失败不处理），代价是键盘（Esc / 方向键）不保证可操作菜单，鼠标点击与点菜单外关闭由系统菜单自身保证
- 静默整屏截图：`App::captureFullScreenSilent()` 使用 `Util::captureScreen()` + `Util::buildSavePath()`（支持 `{{YYYY}}` 等时间标记展开，根目录 `图片\SnowAir`）+ `Setting::addHistoryItem()`；`Util::saveToFile()` 目前只做 PNG 编码，因此固定 `.png`

## 10. 演示模式 / 全屏画布（源：Src\Win\WinCap.cpp + Src\Tool\ToolCap.cpp）

托盘「演示画布」进入全屏画布模式，三项关键要求：

| 要求 | 实现 |
|---|---|
| 画面实时 | `demoMode=true` + `hideScreenImg=true`：不绘制会话开始时的静帧；`WinCap::layout()` 在演示模式下跳过整个 cutMask 绘制（不压暗 / 不描边 / 不控点 / 不标签），桌面从 DComp 窗口的透明像素直接透出 |
| 无框选 | 选区仍设为整屏（`maskRect = 整屏`，标注引擎需要 `hasRect()`），但不绘制任何像素；不进入 `CapStage::Select`，`stage` 直接为 `Adjust` |
| 工具栏默认顶部居中 | `WinCap::layoutTool()` 中演示模式单独分支：`x = 窗口x + (w - 工具条宽)/2`、`y = 窗口y + 12dpi`；只对主工具条生效（`tool != toolSub`），属性栏仍挂在主栏下方 |

工具条槽位与图标见 `ToolCap::applyDemoLayout()`：

```
矩形 / 箭头 / 画笔 / 文字 / 序号 / 马赛克 / 橡皮擦 / 渐隐画笔 ┊ 撤销 ┊ 重置画布 / 穿透 / 取消
```

- 与截图工具栏的差别：没有椭圆，也没有贴图 / OCR / 翻译 / 长截图 / 保存 / 完成；多出渐隐画笔、重置画布、穿透
- 演示模式不弹出二级子工具气泡（马赛克与水印在布局中是独立槽位，`ToolCap::demoLayout` 直接返回）
- 默认工具由「功能设置 → 演示 → 默认工具」决定：0 渐隐画笔（默认）/ 1 画笔 / 2 无；`laser` 不是独立标注工具，实现为画笔 + `toolSub->isPenFade`，按钮选中态由 `ToolCap::applyDemoSelected()` 单独维护
- 手写笔（Windows Ink）：`Ling::WinBase` 的窗口过程旁路读取 `WM_POINTER*` 的 `POINTER_PEN_INFO`（pressure / tiltX / tiltY / rotation / PEN_FLAG_INVERTED），但仍把指针消息交给 `DefWindowProc`，保留系统把笔接触提升为鼠标消息的既有输入链路；画笔 / 软笔 / 渐隐画笔只在当前鼠标消息由笔产生（`GetMessageExtraInfo` 签名）且设备支持压力时按真实笔尖数据改变笔迹宽度：压力缩放基准半径，倾斜给扁笔尖并决定椭圆方向，有旋转传感器时由 rotation 决定椭圆长轴方向（`Shape/InkNib.h`），鼠标与触摸路径不变（硬笔等宽、软笔速度模拟）。笔尾橡皮（`PEN_FLAG_INVERTED`）按下即临时进入擦除，不改变当前工具与样式，抬笔自动恢复；截图/演示主画布、贴图（自动进入编辑）与图片编辑器都接入这条路径
- 「穿透」= `WinCap::toggleDemoThrough()` → `setMouseTransparent()`（`WS_EX_TRANSPARENT`，鼠标交给桌面，标注保留在屏幕上；工具条是独立顶层窗口，穿透时仍可点击）
- 「重置画布」= 清空 `history->shapes`；「取消」= 清空并关闭窗口

图标字体：`Src/Res/SnowAirIcons.ttf`，字码表与 `Src/Tool/IconCodes.h` 一致。

## 11. 构建输出编码

`cl.exe` 因 vcxproj 中的 `/utf-8` 会按 UTF-8 输出诊断信息，而中文 Windows 控制台默认 CP936(GBK)，中文警告会显示为乱码（不影响编译）。

控制台执行 `chcp 65001` 可修复；构建日志重定向到文件时按 UTF-8 读取，例如 `Get-Content log -Encoding UTF8`。

## 12. 剪切板浮层（源：Src\Win\WinClipboard.cpp / .h）

默认全局热键 **Alt+V**：以鼠标为中心展开一个 360×520 的剪贴板浮层，样式与晾衣架的信封气泡一致
（标题栏 + 搜索框 + 分类设置 + 分类胶囊 + 卡片列表），但**不抢焦点**。关闭只走四条路：标题栏 ×、Esc、点面板外的空白处、再按一次 Alt+V —— 点卡片正文（＝直接贴进前台输入栏）/ 右上角操作 / Enter 都只做事，不会把面板收起来。

### 入口与注册

| 项 | 位置 / 值 |
|---|---|
| 全局热键 id | `open_clipboard`（`Setting.cpp` 的 `kHotkeys`，msgId = 115） |
| 默认键位 | `defaultShortcutOf()` 返回 `Alt+V`（配置里没写过这一行时生效） |
| 动作 | `Setting::runHotkeyAction()` → `WinClipboard::toggle()`；已打开则关闭 |
| 其它入口 | 托盘 / 设置窗口执行前调 `WinClipboard::closeIfOpen()`；其它全局热键调 `closeIfOpenUnlessPinned()`：窗口固定时不收面板 |
| 设置页 | 「全局热键 → 剪切板 → 打开剪切板」；`WinSettingHotkeys.cpp` 里已从「功能开发中」名单移除 |

### 窗口与焦点模型

- `createNativeWindow(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, WS_POPUP)`，
  物理尺寸 `360×520 × dpi`，dpi 取光标所在显示器；**以鼠标为中心**展开，贴边时夹回工作区。
- 标题栏：左侧 `Icon::Logo`（绿色）+ `SnowAir 剪切板`，**按设置窗口标题栏**（不是品牌区）对齐：
  Logo 16、标题 12（系统标题栏字号）；右侧 **窗口固定**（`Icon::Pin`）与 **关闭**（`Icon::Cancel`）。
  标题栏空白处按住可拖动窗口（`SetCapture` + `GetCursorPos` 算屏幕位移）。
- **窗口固定**不是切换置顶（窗口始终 `WS_EX_TOPMOST`），而且**是持久状态**（存 `features.clipboardPinned`，下次呼出/重启后仍固定）：固定后点面板外 / 失去焦点 / **其它全局热键**都不收起，
  直到点关闭、Esc 或再按 Alt+V；未固定时保持原来的「点外即关」。
  这样剪切板是独立面板，截图、录屏等热键照常执行，但不会把锁定的面板收掉。
- 呼出时只 `ShowWindow(SW_SHOWNOACTIVATE)`：前台窗口不变、输入光标不动。
- 浮层打开期间挂两个低级钩子（都在 UI 线程回调）：
  - `WH_KEYBOARD_LL`：Esc 关闭、↑↓/PgUp/PgDn/Home/End 改选中、Enter 复制选中项、
    Backspace 删搜索字、可打印字符直接进搜索框（不抢焦点时没有输入法，只支持直接输入）；
    其它功能键（F1~F24 / PrintScreen / ScrollLock / Pause）先同步关闭浮层再放行，保证截图热键不把浮层拍进去。
    **窗口固定后**若前台不是本窗口，键盘钩子直接放行 —— 固定窗是浮动窗，不能继续吞用户的全局输入。
  - `WH_MOUSE_LL`：点面板外关闭（不吞点击，点击照常落到目标窗口；窗口固定时不关闭）；滚轮在面板上时滚动列表并吞掉，
    避免滚轮落到后面的程序（未激活的窗口收不到 `WM_MOUSEWHEEL`）。
- **点搜索框 / 分类弹窗才临时激活窗口**：先 `SetNoActivate(false)` 摘掉 `WS_EX_NOACTIVATE`，再 `SetForegroundWindow` + `SetFocus`，
  让 Ling `TextBox` 拿到真实焦点与输入法上下文（中文搜索）；关闭/复制后 `SetForegroundWindow(prevForeground)` 把焦点还给原窗口。
  每次从面板以外的前台切回来都会重新记录 `prevForeground_`（固定面板可能开很久，不能只记第一次）。
  点面板外关闭时不还原焦点（点击本身已经激活了目标窗口）。
- **面板失焦 / 还完焦点后立刻 `SetNoActivate(true)` 装回 `WS_EX_NOACTIVATE`**：固定面板会一直开着，
  不装回去的话下一次点卡片 Windows 会先激活面板，`Ctrl+V` 就打到面板自己身上（表现为点了没反应、要再点一下目标窗口才粘贴）。
  因此卡片 / 按钮点击永远不会抢前台；未激活的窗口收不到 `WM_MOUSEWHEEL`，滚轮仍由 `WH_MOUSE_LL` 转给面板。
- `Ctrl+V` 补发有上限：前台仍是面板时每 `kPasteDelayMs * 3` 重试，最多 8 次后放弃，避免迟到的粘贴打到别的窗口。
- 未固定时，已激活的浮层若焦点被别的程序拿走（`onBlur`）会自动收起；固定后不收起。

### 数据与复制

- 列表数据：**软件历史 + 剪切板合并**，不另起炉灶。`getHistoryItemsForUi()` 的截图/图片文件条目 +
  `getClipboardItems()` 的文字/图片/文件条目，按 `createdAt` 排新→旧；
  类型统一为 **截图 / 长截图 / 屏幕录制 / 贴图 / 文字 / 图片 / 文件**；历史卡片沿用历史记录页的来源标签
  （截图 / 长截图 / 屏幕录制 / 贴图 / 截取全屏 / 焦点窗口 / 自动保存，见 `SourceTypeTag`），
  剪切板里复制自本软件历史目录的文件也按它在历史里的来源显示，不再一律写「图片」；截图直接按图片卡片渲染，
  不再出现「自己的截图算文件」。
  剪贴板里的**文件**条目如果每个路径都能在历史里找到（本软件产出的截图 / 录屏），面板直接丢掉这张剪贴板卡：
  历史里已经有一条带缩略图的条目，否则录一段视频会同时出现「文件名卡 + 预览卡」两张。
- 复制回剪切板：文本 `Ling::Util::setTextToClipboard`；文件 `Util::addFilesToClipboard`；
  截图工具 / 图片编辑等通用图片输出走 `Util::saveToClipboard`。`Util::saveToClipboard` /
  `Util::addFilesToClipboard` 内部会 `markOwnClipboardWrite()`（避免监听端再记一条，
  录屏收尾把成片放进剪贴板时尤其重要）；只有 `source == "clipboard"` 的条目才
  `touchClipboardItem(id)`，历史文件不挪索引。
- 面板内复制图片/截图：`Util::loadImagePixels` 解码一次，`PutBgraOnClipboard()` 只写一份 32bpp `CF_DIB`
  （不重新 PNG 编码，最快）。所有 `OpenClipboard` 统一走 `Util::openClipboardWithRetry()`
  （15 次 × 10ms），被 Win11 剪贴板历史 / 云同步 / 输入法短暂占用时不会一次失败就整次复制失败。
  图片卡片复制失败时**不会**把文件路径当文字贴出去。
- **列表即时刷新**：系统剪贴板捕获到新内容后触发 `Setting::clipboardContentAdded`，浮层开着就重载当前剪贴板分页并回到顶部，
  让新条目立即可见；旧下标上的键盘选中 / 悬停一并清掉。
  标签编辑窗开着时跳过这次刷新（它按卡片下标保存标签，提前重排会指到别的条目）。
  面板自己的复制 / 改标签 / 置顶 / 删除只做局部更新，不经过这条通知。
- 删除（悬停卡片右上角垃圾桶）：剪切板条目 `removeClipboardItem(id)`；历史文件 `removeHistoryItem(id, true)`
  （截图文件也一起删，否则目录扫描又会出现）。
- 分类胶囊：内置（全部/截图/文字/图片/文件；收藏/录屏/其他/贴图/色值/链接默认隐藏）+ 自定义（按标签匹配）；
  搜索对正文、路径、文件名、尺寸、标签做不区分大小写匹配。收藏默认「⭐ + 隐藏标题」，拖拽 ghost 只显示分类名。
  「色值/链接」按 `Util::clipboardTextKind` 识别并落 `items.textKind`，分类查询按列过滤；「文字」仍包含它们。
- 筛选卡片（漏斗）里的标签胶囊：悬停时右上角浮出红色删除角标（与「分类设置」里自定义分类的 × 同一套：
  圆心从胶囊右上角往内缩 5px、半径 7、红底白叉）。
  点角标弹删除确认（标题「删除标签」+「「X」会从所有条目上移除，确定删除吗？」+ 取消 / 删除，
  Esc / Enter 也能操作）；确认后从所有条目上删掉该标签，如果它还是自定义分类就连分类胶囊一起删。
  确认框是筛选卡内的一块压暗卡片，不另开窗口。
- **分类设置**（搜索框右侧漏斗）：两张分类卡（显示中 / 已隐藏）；拖拽移动、排序；双击任意分类改名（标题统一「修改分类」）：
  内置分类只改显示名，清空名称确定=恢复默认，自定义分类清空=取消；设置页悬停改名的默认分类显示原名（排第一前缀「默认分类：」），
  第一个默认分类未改名时悬停显示「默认分类」；导航不弹提示。自定义分类右上角 `x` 是唯一删除入口；`+` 新建分类弹小模态（回车创建、Esc 取消），确定/取消/Esc/点外部只收弹窗、面板不关。
  弹窗标题右侧「隐藏标题」胶囊开关（开=隐藏，关=图标+文字；无图标时也能切，胶囊退回文字）；输入框左边图标按钮
  （未选图标显示禁止），点开分组 emoji 选择层：第一格禁止、悬停高亮、滚轮、单色字形，按本机 Segoe UI Emoji 过滤；
  已存图标缺字时胶囊退回文字、弹窗按钮显示禁止，选择层把原图标排在禁止右边按缺字方框显示（数据保留）。
  图标/开关存 `clipCategories.looks`；顺序/隐藏/改名/图标都在 `local.json` 的 `clipCategories`，不能写 `clipboard.categories`
  （历史落盘会冲掉）。旧配置：order 缺 color/link 时自动隐藏；与内置同名的旧自定义分类并入内置。
- 卡片标签行：类型标签 + 自定义分类标签（内容下面）；`+` **常驻**在最后一个标签右边（不依赖悬停），
  点开**标签编辑窗**（`ClipTagWindow`，见下）可给该条目增删标签。标签复用历史数据：
  历史文件写 `getHistoryTags()` / `setHistoryTags()`，剪切板条目写 `getClipboardTags()` / `setClipboardTags()`；
  分类由「新建分类」显式维护（只给条目打标签不会自动长出分类胶囊），
  因此「新建分类 → 给卡片打标签 → 点胶囊筛选」仍是闭环的。
- **标签编辑窗**（`Src/Win/ClipTagWindow.cpp / .h`）：点卡片标签胶囊或标签行末尾的 `+` 打开。
  以前它画在面板里，标签一多就比 360×520 高、被面板客户区裁掉；现在做成**独立置顶小窗**，
  正对面板居中、**限制在面板范围内**（owned + `WS_EX_TOPMOST`，视觉上就是面板里的一层弹窗，面板同时压暗）。
  窗口宽 340（逻辑像素），高度上限 = 面板高 − 上下各 8px；标签多了超过上限时中间的标签区滚动
  （只靠滚轮，不画滚动条），已选标签 + 输入框 + 取消 / 确定固定在底部，永远可见。
  分类名与所有条目上用过的标签（带条数）都可点选 / 取消；输入框回车 / 确定 = 提交当前词并保存，
  Esc / 取消 / 点面板或别处 = 丢弃；打开时接管焦点（中文输入法需要真实焦点），关闭后把焦点还给打开前的窗口。
- 停悬预览：设置里打开「悬停预览」后，鼠标停在卡片上会在面板外弹出大图（1:1）/ 文字气泡 / 文件卡，
  与设置页历史记录共用同一个 `ShotPreview`（`Src/Win/ShotPreview.h`，内部是历史页的 `ShotPreviewWindow`）；
  间距只有一档口径：`kHoverPreviewGap`(24 逻辑像素) × DPI，图片 / 文字 / 文件、左摆 / 右摆一律相同，
  且图片窗口尺寸 = 解码后的位图尺寸（`decodedSize`），图片恒铺满整窗、锚点侧不会有透明带；
  滚动、拖动、弹窗、分类设置、筛选等状态一律收起。预览内容是按「卡片下标」缓存的，`RebuildShown()`
  （删除 / 换分类 / 搜索 / 换标签）第一件事就是 `HideHoverPreview()` —— 否则删掉当前卡后鼠标不动，
  右侧会继续挂着已删掉的内容，下标顺移后还会把新卡误判成「同一张卡」不再更新。
- 弹窗按钮（标签编辑窗 / 新建·重命名分类）：与晾衣架插件同一套——取消 = `SettingTheme::card` 底色
  （悬停 `SettingTheme::dialogCancelHoverColor()`），主按钮 = `primary`（悬停 `SettingTheme::lightenColor(primary, 0.09f)`、
  文字 `primaryForeground`），6px 圆角；配色 helper 收在 `SettingTheme.h` 里，两处共用。
- 卡片：日期 + 元信息（图片尺寸）同一行；文本卡片显示 UTF-8 大小；截图/图片只显示缩略图（220×200 内）；
  文字最多 3 行，文件显示文件名+父目录；类型/自定义标签在内容下面；悬停不换底色，只显示右上角复制/收藏/贴图/删除。
  时间左边显示来源应用图标（记录 `items.sourceApp`，按 exe 取图标并缓存；无来源不显示）。
  标签行最右边是「置顶」按钮（`Icon::PinTop` = U+E69C）：只有鼠标到右下角按钮区才显示；置顶卡片排最前、
  加 30% 浅绿 1px 描边（`items.pinned`）；「+」在它左边。图标字体更新到 5228143 新版（旧码点保留）。

### 绘制与命中

- 整窗 4 个 Ling 节点：透明 `body` + 全幅 `Ling::Canvas`（自绘）+ 绝对定位的 `Ling::TextBox`（搜索框）+
- 搜索框占位文字两种状态必须像素对齐：普通状态由 `Ling::TextBox` 自己画占位，分类设置页里 TextBox 被隐藏、改由 Canvas 补画（`searchRect_.left + 10px`）。所以 TextBox 的内边距设成 `setPadding(10, 0, 10, 0)`（默认是 6），否则同一句「搜索剪切板…」会在两态间左右跳 4px。
  分类拖拽 ghost 节点。标题栏、按钮、卡片、胶囊、分类设置页、滚动条、缩略图、悬停说明全部画在 Canvas 上，只画可见行 ——
  300 条历史也不会一次性建几百个控件。
- 纵向布局（逻辑像素）：标题栏 40 → 搜索行 48..80（漏斗按钮在右侧）→ 分类胶囊 90..116 → 列表 126..510。
- 分类设置页：内容区 `90..510` 分成上（40%）下两张圆角卡；分类胶囊高 34、8 圆角、自动换行；
  上卡底部固定一条 `+ 新建分类` 按钮，下卡没有分类时画拖拽提示。没有「完成」按钮，再点漏斗或 Esc 退出。
  自定义胶囊右上角画 `x`，悬停变红；拖拽时 Canvas 只画插入线，跟手 ghost 用独立 Ling 节点（同设置页外观拖拽），
  鼠标移动只改节点位置，不整张重绘。
- 配色全部取 `SettingTheme`（浅/深色自动跟随），面板圆角 12、卡片圆角 8、搜索框高 32、胶囊高 26。
  **卡片间距照搬信封气泡**：卡高 = 70 + 内容高（文字 1~3 行 × 行距 18 / 色值 44 / 图片·截图按比例缩到 240×200 以内且不小于 24 / 文件 44），
  底部标签行 16 高、上下各 10 内边距。
- 色值、文件两种卡片直接套「贴屏」（`ClipPin`）同款：
  - 色值卡的两行各自可点：点 HEX 行输出 `#RRGGBB`、点 RGB 行输出 `rgb(r, g, b)`（`PasteText`：写剪贴板 + 80ms 后补 Ctrl+V）。命中区按文字实测宽度收紧（+8px 余量，避免加粗/染色后字宽变大被省略号裁掉），**只有鼠标真的压在那行文字上**才算悬停：悬停时该行文字加粗（`DWRITE_FONT_WEIGHT_BOLD`），压在行内右侧空白处不触发。点中的那一行文字会**平滑染成绿色再淡回原色**（`ColorLineFlashFactor`，复用卡片绿描边的 `kCopiedFlashMs` / `kFlashInMs` / `kFlashOutMs`：50ms 渐入 → 150ms 保持 → 100ms 渐出），不给整卡描边；色值行不弹气泡。颜色插值的每个通道用**有符号 int** 再 clamp（用 `uint32_t` 相减会回绕，插值会闪出黑 / 粉这类鬼颜色）。
  - 色值：左侧 36 圆角色块（6 圆角 + 1px 细描边，浅色/白色也有边界），右侧两行 ——
    上面是复制进来时的格式、下面是另一种（HEX ↔ RGB），字体同贴屏（13 / 11）；
    类型标签也显示「色值」。判定与面板 / 贴屏 / 历史记录 / 晾衣架共用 `Src/ColorText.h`（`ParseAll` / `ParseToken` / `FormatHex` / `FormatRgb`），规则见下一条；
    `Entry::isColor` 在 `ReloadItems` 里算一次，卡片高度不再走文字测行。
    `ColorText::ParseAll` 与晾衣架 `CardType.h` 的 `ParseColors` 同一套完整规则：`#RGB` / `#RRGGBB` / `#RRGGBBAA`、`rgb()` / `rgba()`（分量允许小数，alpha 支持 0~1 或 0~255）、**不带 `#` 的 HEX**、空白分隔的**多个色值**；整段必须只由「色值 + 空白」组成，且单独一个不带 `#` 的 3 位 HEX 不算（`666` 太像数字）。面板 / 历史的色值卡只处理「整段恰好一个色值」，多色值文本仍按文字卡显示（贴屏会把每个色值排成一行）。
  - 文件：左侧系统类型图标（`Util::typeIconPng`，36 槽 / 34 图标），右侧文件名 + 目录（多文件显示「N 项」），
    和贴屏的文件行一致；拿不到系统图标时退回图标字体（文件夹 / 插件图标）。
  **复制的文件如果全是图片（png / jpg / webp…，且不是文件夹），不算文件卡片**：直接当图片条目处理 ——
  出预览图、类型标签是「图片」、进「图片」分类。
- 图片缩略图用 WIC 解码 + 缩放后缓存成 `ID2D1Bitmap`（按路径），最大 **240×200**（逻辑像素，
  `kThumbW/kThumbH`，小图不放大），失败回退到图片图标；
  截图/图片卡片走同一套缩略图；卡片里的预览图带 **5px 小圆角**（`kThumbRadius`）——
  `DrawBitmap` 不支持圆角裁切，所以用圆角几何 `ID2D1RoundedRectangleGeometry` 做
  `PushLayer` 蒙版把四个直角裁掉，几何/图层创建失败时退回直角绘制。
- 悬停说明：**独立置顶小窗**（`ClipTipWindow`，`WS_EX_NOACTIVATE | WS_EX_TRANSPARENT`，鼠标穿透、不抢焦点），外壳复用 `ToolbarChrome::paintPropBubble`（10 圆角、6px 小三角、无描边，左右 12 / 上下 8 内边距），配色同设置页「?」提示（深色模式浅底深字、浅色模式深底白字）；提示**默认贴在锚点上方**、尖端朝下（标题栏按钮的气泡正好落在面板外，不挡搜索框）；只有上方会超出屏幕边缘时才自适应翻到下方，两边都不够时选空间大的一侧；横向只夹在工作区内 —— 所以**可以画到面板外面**，不再被 360×520 裁掉。
- 有悬停提示的锚点：标题栏的窗口固定 / 关闭、搜索框右侧的分类设置、卡片右上角的复制 / 上屏（`clip.pinToScreen`） / 删除、标签胶囊（`clip.tagEdit` 修改标签）以及末尾的「+」（`clip.tagAdd` 新增标签）；同一锚点只搬一次窗口，鼠标离开、按下、滚轮、淡出、切 dpi 时都会收掉。
- 列表右下角常驻一个小胶囊「共 N 条」（`clip.totalCount`，N 是当前筛选 / 搜索后的条数 `shown_.size()`）：画在列表裁剪区里，压在卡片上方，滚动时一直在。
- 命中测试在窗口坐标（物理像素）上做：标题栏按钮 → 标题栏拖动 → 标签编辑窗（独立窗口）→ 分类设置页（自定义 x / 分类胶囊拖拽 / 新建按钮 / 漏斗）→
- 光标：卡片本体（正文 / 缩略图）是普通箭头；只有可点的控件（卡片右上角三按钮、标签胶囊与「+」、分类胶囊、漏斗、标题栏按钮、菜单 / 模态按钮）切换成手型，搜索框仍是 I 形。
  搜索框 → 分类胶囊 → 悬停操作按钮 → 标签行 `+` → 滚动条滑块/轨道 → 卡片 → 空白（关闭）。
- 分类胶囊拖拽：按下记录起点并 `SetCapture`；移动超过 4px 才算拖拽，按落点所在卡（显示/隐藏）和最近胶囊计算插入位置；
  鼠标移动只移动独立 ghost 节点，落点变化时才整张重绘（插入线）；松开时把分类对象在 `categories_` 中移动、设置 `hidden`，
  再存 `order`/`hidden`；单击不改变分类状态。
- 滚动条可拖动（`SetCapture` + `onMouseUp`/`onCaptureLost` 复位），轨道点击翻页；滚轮也可滚动。
- 鼠标移到卡片上即选中（`sel_`）；**点卡片 = 直接把这条内容贴进前台窗口的输入栏**
  （内容先写剪贴板，80ms 后补一次 `Ctrl+V`，见 `PasteShown` / `kPasteTimerId`），**不关闭面板**，
  点中的卡片会有一圈绿色描边（共 300ms：透明度 50ms 缓入 → 保持 → 100ms 缓出，`FlashAlpha()` 按 smoothstep 算、`kFlashTickId` 每 16ms 重绘一次）。
  右上角「复制」按钮只写剪贴板、不发送粘贴；Enter 与点卡片同义。
  面板内空白处点击什么都不做，避免误点把面板关掉。
  悬停/选中不画底色或描边，只有操作按钮依赖 `hover_` 出现；标签 `+` 常驻。
- 正文行距固定 `kCardLineSpacing = 18`（`DWRITE_LINE_SPACING_METHOD_UNIFORM`，测量与绘制同一口径）：
  ☑ / emoji 这类回退字形不会再把某一行撑高，同一张卡片里每行间距一致；
  正文盒按实测行高定高，上下留白 2 / 12（日期行有 20px 按钮高度、标签是带底色胶囊，视觉上等距）。
- 彩色 emoji：`DrawTextInRect` 的 `DrawTextLayout` 必须传 `D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT`，
  否则 Segoe UI Emoji 只画单色轮廓（卡片里 😀 / ✅ 变黑白）。Ling 的 `Text.cpp` 也是这么画的。
- 淡入淡出：打开时把根 `body->visual.Opacity` 从 0 动画到 1（`kFadeTimerId`，16ms × 10 步 ≈ 160ms）；
  关闭（× / Esc / 点面板外 / 失焦）先淡出再 `DestroyWindow`；`closeIfOpen()`（抓屏前）、退出、
  以及关闭途中再按一次 Alt+V 走立即关闭，避免动画被截进画面。

### 生命周期

- 全局 `std::unique_ptr<WinClipboard> gClip`；`onDestroy` 里把 `gClip.reset()` 投递到 `Ling::App::get()->dq`，
  避免在窗口消息派发途中析构自己。
- `RequestClose()` 把销毁也投递到调度队列；`closeIfOpen()`（截图/托盘入口）是同步销毁，防止浮层出现在截图里。
- `App::onBeforeQuit` 注册一次同步关闭，避免静态析构阶段再碰窗口系统。
- `UninstallHooks()` 只摘自己装的钩子（`hookOwner_ == this`），旧实例收尾不能摘掉新实例的钩子。

### 文案

新增 `clip.searchPlaceholder` / `clip.noMatch` / `clip.categorySettings` / `clip.categoryHint` /
`clip.addCategory` / `clip.hiddenHint` /
`clip.pinWindow` / `clip.unpinWindow` / `clip.close`（中/英，`Native/Lang/*` 与内嵌的 `Src/Res/lang.*` 两份都要改）；
改完要递增 `Src/Res/Resource.rc` 里的 `LANG_BUILD_STAMP`，否则 rc 不会重新打包语言资源。

## 13. 快捷翻译浮层（源：Src\Win\WinQuickTranslate.cpp / .h）

默认全局热键 **Alt+C**：`Setting.cpp` 的 `kHotkeys` 里 id `quick_translate`（msgId 116），
`defaultShortcutOf` 给默认键位；设置页「全局热键 → 翻译 → 快捷翻译」那一行不再置灰（去掉了
`isPendingHotkey`）。按下呼出 / 再按收起。

### 窗口与布局

- 与剪切板浮层同一套窗口模型：`WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW` + `WS_POPUP`，
  **360×520**（与剪切板同尺寸）、贴光标的**右上角**展开（面板底边在光标上方、左边在光标右侧）；
  右边放不下就翻到左侧、上边放不下就翻到下方，最后夹回工作区。淡入淡出与剪切板同参数
  （`kFadeStepMs 8` / `kFadeSteps 2`）、`onDestroy → dq` 释放全局 `gQuick`。
- 标题栏：绿 `Icon::Logo` + 「SnowAir 快捷翻译」/ 窗口固定 + 关闭；空白处按住可拖动。
- 窗口可**拖边 / 拖角缩放**：没有原生边框，6px 边缘由窗口自己的 `onMouseDown` / `onCursor` 接管
  （四边四角 + 缩放光标），最小正文 320×300、夹在工作区内。缩放**只在本次呼出内有效**，
  关掉再呼出回到默认 360×520；历史卡展开时窗口宽 = 正文宽 + 190。
- 输入框是多行 `TextBox`，**自带内部滚动**：文字超过 86 高时滚轮 / 右侧细滑轨可滚，
  光标始终滚进可视区；未激活时滚轮同样由鼠标钩子转发，不会滚到后面的程序。
- 内容直接复用设置页的 `WinSettingQuickTranslate`（`compact=true`）：标题栏下是语言切换
  → 消息区 → 同款输入框（服务 / 字数 / 发送）；语言下拉宽 124、气泡最大宽 280、内边距 12。
  空态沿用 `quick.welcome`（“输入文本开始翻译吧~”）。
- **翻译历史侧栏（独立卡片）**：标题栏里「窗口固定」左边是展开按钮（与固定/关闭同 26×26，
  `Icon::Expand/Collapse`）。点开后**默认从正文右侧**出现一张 **180 宽、与正文卡等高的独立圆角卡**
  （与设置页同一份会话数据 + 新建 / 清除 / 删除）；右侧剩余空间不足 190px 时才翻到左侧。
  两张卡之间留 10px 缝、缝里透出桌面。
  语言切换这一行在浮层里**保持默认宽度**：源/目标下拉各 146、互换键 36，窗口拖宽后不再拉伸，
  多余宽度留在右侧；下拉弹层宽度按按钮实际宽度对齐。
  展开时窗口**一次性**加宽到 550（右侧展开只加宽、不移动；左侧展开向左平移 190），
  页面里用一个 `flexGrow` 占位吃掉多出来的宽度，正文卡（360）屏幕位置不动；
  动画只改历史卡宽度，窗口不再逐帧 resize —— 所以正文不会抖/闪。收起动画结束后才把窗口
  缩回 360。页面根用 `flexDirection: Row / RowReverse` 切换历史卡在左还是在右；子节点顺序固定为
  「占位 → 历史卡 → 正文卡」，占位永远在历史卡的**外侧**，于是右侧布局时历史卡从正文右边**向右**
  长、左侧布局时从正文左边**向左**长，靠正文的那条边固定不动（缝在浮层里恒为 10px）。
  标题栏只挂在正文卡顶部的 `chromeSlot` 里 —— 历史卡从顶部就是独立的一张卡，没有标题栏。
  拖动正文卡标题栏会同步更新正文锚点。
- 浮层每次打开都是**新会话**（不受「每次打开新建会话」开关影响），翻译结果照常写进设置页的「翻译历史」
  （`quickTranslate/history`）。两边同时打开时以最后保存的为准。

### 呼出时的选区

1. `Setting::getForegroundSelectedText(&hasTextPattern)`：UIA TextPattern 读前台选区，**不改剪贴板**。
   `hasTextPattern` 区分「真没选中」和「这个程序不提供 UIA 选区」。
2. 有文字 → `page_->submitText()`，面板**不抢焦点**，前台程序保持不动，结果直接出现在消息区。
3. 没有文字且 `hasTextPattern == true` → 真没选，**保持不激活**（输入框占位文字和空态提示都可见），
   点一下内容区才进入编辑态。
4. `hasTextPattern == false`（老程序 / 部分 Electron）→ 等热键修饰键松开，模拟一次 Ctrl+C 读剪贴板：
   - 终端类窗口（`ConsoleWindowClass` / Windows Terminal / mintty / PuTTY）跳过 —— Ctrl+C 在那里是中断；
   - **修饰键没全松就绝不发 Ctrl+C**：先等 Alt/Ctrl/Shift/Win 全部抬起，再等 40ms 稳定窗口；
     一直按着超过 700ms 就直接放弃本次兜底 —— 否则 Alt+C 会变成 Ctrl+Alt+C，
     误触 QQ 这类把「长截图」绑在 Ctrl+Alt+C 上的全局热键；
   - 复制到的文本按「本软件写入」标记（`markOwnClipboardWrite`），避免剪贴板历史重复；
   - 复制是异步的：序号变了但文本还没写完时会继续轮询到超时（700ms），仍读不到或读到非文本就保持不激活。

### 关闭与固定

- 关闭：标题栏 ×、Esc、点面板外、再按 Alt+C；其它全局热键 / 设置窗 / 托盘动作都会先收起（固定时不收）。
  打开设置中心走的是 `WinQuickTranslate::closeIfOpenUnlessPinned()`：固定后的面板会留在设置窗上方。
- 「窗口固定」持久化到 `features.quickTranslatePinned`；固定后点外、失焦、其它热键都不收，
  直到关闭或再按热键。
- 未激活时 Esc / 点面板外靠 `WH_KEYBOARD_LL` / `WH_MOUSE_LL`；激活后靠窗口 `onKeyDown` / `onBlur`。
  语言/服务下拉是 `SettingUi::Popup` 独立窗口，点它不算「点面板外」（`optionsPopupHwnd()` 排除）。
  未激活时窗口收不到 `WM_MOUSEWHEEL`，鼠标钩子会把滚轮按原坐标 PostMessage 回面板：
  鼠标停在消息区或历史卡上都能滚，不会滚到后面的程序；浮层里这两个滚动区在内容超出时
  显示细滚动条（设置页保持无条）。
- 呼出时**一律不激活**（有没有选区都一样）：输入框占位文字与空态提示保持可见，前台程序不动；
  第一次点内容区才摘掉 `WS_EX_NOACTIVATE`（与剪切板搜索框同一套），点输入框才真正进入编辑态。
