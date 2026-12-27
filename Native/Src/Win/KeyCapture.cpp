#include "pch.h"
#include "../Lang.h"
#include "../Setting.h"
#include "../Tool/IconCodes.h"
#include "HotkeyHook.h"
#include "KeyCapture.h"
#include "SettingTheme.h"
#include <algorithm>

namespace
{
    constexpr UINT kSpinnerMs{ 100 };
    constexpr uint32_t kCaptureBg{ SettingTheme::brandGreen };
    constexpr uint32_t kCaptureFg{ 0xFFFFFFFF };

    // 加载指示帧：按「加载 1 ~ 加载 8」顺时针轮换
    const wchar_t* kSpinnerFrames[] = {
        Icon::Loading1, Icon::Loading2, Icon::Loading3, Icon::Loading4,
        Icon::Loading5, Icon::Loading6, Icon::Loading7, Icon::Loading8,
    };
    constexpr int kSpinnerFramesCount = 8;

    // 修饰键 vk → MOD_* 位。钩子那边已把左右修饰键归一成 VK_CONTROL / VK_SHIFT / VK_MENU，
    // 这里仍把左右写法一并认下，免得换条输入路径就漏
    UINT modBitsOf(UINT vk)
    {
        switch (vk) {
        case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL: return MOD_CONTROL;
        case VK_MENU: case VK_LMENU: case VK_RMENU: return MOD_ALT;
        case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT: return MOD_SHIFT;
        case VK_LWIN: case VK_RWIN: return MOD_WIN;
        default: return 0;
        }
    }

    // 修饰键位 → 落盘键名。Win 统一写 Win（左右 Win 都是 MOD_WIN，注册时不区分），
    // 与 KeyCapture::joinKeys / 默认键位表 / 保留键表里的写法保持一致。
    const wchar_t* modNameOf(UINT bit)
    {
        switch (bit) {
        case MOD_CONTROL: return L"Ctrl";
        case MOD_ALT: return L"Alt";
        case MOD_SHIFT: return L"Shift";
        case MOD_WIN: return L"Win";
        default: return L"";
        }
    }
}

KeyCapture::~KeyCapture()
{
    shutdown();
}

void KeyCapture::init(Ling::WinBase* win, UINT timerId,
    RefreshFn refresh, CommitFn commit, ClearFn clear, ValidFn valid)
{
    win_ = win;
    timerId_ = timerId;
    refresh_ = std::move(refresh);
    commit_ = std::move(commit);
    clear_ = std::move(clear);
    valid_ = std::move(valid);
}

void KeyCapture::begin(Ling::Button* btn, const std::wstring& id, StyleFn style)
{
    if (!win_ || !btn || id.empty()) return;
    if (active()) {
        if (btn_ == btn) { end(); return; }   // 再点一次同一个框 = 取消
        end();
    }

    btn_ = btn;
    id_ = id;
    style_ = std::move(style);
    heldMods_ = 0;
    modOrder_.clear();

    // 清空按钮内置文本，改用自定义的两个子节点（加载指示 + 文案）。Button 的内置 Text
    // 固定为 flex 首个子节点，无法插入到加载指示左侧，因此先置空，再以 (spinner, label) 居中排列。
    btn_->setText(L"");
    if (style_) style_(btn_, true);
    // Button 默认 column：改成 row 后转圈居左、文案居右
    btn_->setFlexDirection(Ling::FlexDirection::Row);

    spinner_ = btn_->makeChild<Ling::Label>();
    spinner_->setText(kSpinnerFrames[0]);
    spinner_->setFontFamily(Icon::Family);
    spinner_->setFontSize(16.f);
    spinner_->setColor(kCaptureFg);
    spinner_->setMarginRight(SettingTheme::sp2);

    label_ = btn_->makeChild<Ling::Label>();
    label_->setText(Lang::get(L"shortcut.pressKey"));
    label_->setFontSize(SettingTheme::fontBase);
    label_->setColor(kCaptureFg);
    preview(0);

    // 录制期间挂起全局热键：否则按下的组合键会先被全局热键（RegisterHotKey / 低级钩子）
    // 消费，传不到设置窗口，导致无法录制。
    Setting::get()->suspendShortcutKeys();

    // 再挂一个临时低级键盘钩子接管键盘输入：目标组合可能已被其他进程注册为全局热键，
    // 按键会在系统热键分发阶段被消费，设置窗口收不到 WM_KEYDOWN。录制期间由这里
    // 先行消费所有按键（含系统快捷键），再转回页面。
    HotkeyHook::beginCapture([this](UINT vk, bool up, UINT mods) {
        if (id_.empty()) return;
        if (up) { onKeyUp(vk, mods); return; }   // 松开修饰键：可能是纯修饰键组合落盘
        onKeyDown(vk, mods);
    });

    spinIdx_ = 0;
    win_->setTimer(kSpinnerMs, timerId_);
}

void KeyCapture::end()
{
    if (id_.empty()) return;
    const std::wstring id = id_;
    if (win_) win_->killTimer(timerId_);
    if (btn_) {
        if (spinner_) { btn_->removeChild(spinner_); spinner_ = nullptr; }
        if (label_) { btn_->removeChild(label_); label_ = nullptr; }
        if (style_) style_(btn_, false);   // 结束录制：恢复常态配色
    }
    btn_ = nullptr;
    id_.clear();
    // 先撤录制钩子，再恢复全局热键：顺序反了会让重装后的钩子仍处于消费所有按键的状态
    HotkeyHook::endCapture();
    Setting::get()->resumeShortcutKeys();
    if (refresh_) refresh_(id);
}

void KeyCapture::shutdown()
{
    const bool wasActive = !id_.empty();
    if (win_ && wasActive) win_->killTimer(timerId_);
    // 页面正在销毁：控件会随之释放，不再调用 removeChild、修改样式或刷新文案
    btn_ = nullptr;
    spinner_ = nullptr;
    label_ = nullptr;
    id_.clear();
    if (wasActive) {
        HotkeyHook::endCapture();
        Setting::get()->resumeShortcutKeys();
    }
}

void KeyCapture::handleKey(UINT key)
{
    if (!active()) return;
    onKeyDown(key, asyncMods());
}

void KeyCapture::handleKeyUp()
{
    if (!active()) return;
    const UINT mods = asyncMods();
    // 窗口消息路径不知道抬起的是哪一颗键：按实时状态把已松开的修饰键从顺序表里剔掉，
    // 否则同一个修饰键再按下时会被当成"还按着"，顺序停在旧位置。
    modOrder_.erase(std::remove_if(modOrder_.begin(), modOrder_.end(),
        [mods](UINT bit) { return (mods & bit) == 0; }),
        modOrder_.end());
    preview(mods);
}

void KeyCapture::handleMouseDown(POINT pos)
{
    if (!active()) return;
    if (btn_ && btn_->isPosIn(pos)) return;
    end();
}

void KeyCapture::handleBlur()
{
    if (active()) end();
}

void KeyCapture::handleTimer(UINT timerId)
{
    if (!active() || timerId != timerId_ || !spinner_) return;
    spinIdx_ = (spinIdx_ + 1) % kSpinnerFramesCount;
    spinner_->setText(kSpinnerFrames[spinIdx_]);
}

void KeyCapture::onKeyDown(UINT key, UINT mods)
{
    // Esc 取消本次录制：不写入配置，保持原键位（Esc 本身不参与录制）
    if (key == VK_ESCAPE) { end(); return; }
    // 主键按下即完成录制，不等抬起：抬起时修饰键可能已被提前松开，会被误判为保存，
    // 导致三键组合无法录入。
    const std::wstring keyStr = keyToStr(key);
    if (keyStr.empty()) return;
    // 只按修饰键：先记下并显示出来，继续等主键；
    // 若这行允许"纯修饰键"，松手那一刻才落盘（见 onKeyUp）
    if (isModifierKey(keyStr)) {
        const UINT bit = modBitsOf(key);
        heldMods_ |= bit;
        rememberModifier(bit);   // 记下按下先后，落盘与预览都照它排
        preview(mods | bit);
        return;
    }

    // 裸 Backspace / Delete = 清空这一行（带修饰键时仍按普通组合录制）
    if ((key == VK_BACK || key == VK_DELETE) && mods == 0) {
        const std::wstring id = id_;
        if (clear_) clear_(id);
        end();   // refresh 回调里显示清空后的占位
        return;
    }

    // 组合取"主键按下这一刻"按住的修饰键，排列顺序取实际按下的先后：
    // 先按 Win 再按 Alt 就是 Win+Alt+主键；先按 Alt 就是 Alt+Win+主键。
    std::vector<std::wstring> keys = orderedModifiers(mods);
    keys.push_back(keyStr);

    // 先结束录制，再进行校验与赋值：按钮在确认前必须恢复原值；冲突被取消时不做任何修改
    const std::wstring id = id_;
    end();
    // 最多三键（两个修饰键 + 一个主键）；不合法就丢弃，保持原键位
    if (keys.size() > 3) return;
    if (valid_ && !valid_(keys)) return;
    if (commit_) commit_(id, keys);
}

void KeyCapture::onKeyUp(UINT key, UINT mods)
{
    if (!active()) return;
    const std::wstring name = keyToStr(key);
    if (!isModifierKey(name)) { preview(mods); return; }
    const UINT bit = modBitsOf(key);
    // 纯修饰键：松到"一个不剩"时才算录完，用松开前按住的那些修饰键（按按下顺序）拼组合。
    // 合不合法交给这一行的 valid_ 判：普通命令要求"修饰键 + 主键"，于是这里等同什么都不做。
    // 注意 keys 要在清 heldMods_ 之前取 —— 最后松开的这颗也要算进去。
    std::vector<std::wstring> keys = orderedModifiers(heldMods_);
    heldMods_ &= ~bit;
    forgetModifier(bit);
    if (heldMods_ != 0 || keys.empty()) { preview(mods); return; }
    if (!valid_ || !valid_(keys)) { preview(mods); return; }
    const std::wstring id = id_;
    end();
    if (commit_) commit_(id, keys);
}

void KeyCapture::preview(UINT mods)
{
    if (!label_) return;
    // 预览与落盘同一套顺序（实际按下顺序），用户看到的前缀就是最终键位的写法
    std::wstring prefix;
    for (const auto& name : orderedModifiers(mods)) {
        if (!prefix.empty()) prefix += L"+";
        prefix += name;
    }
    if (!prefix.empty()) prefix += L"+";
    label_->setText(prefix.empty() ? Lang::get(L"shortcut.pressKey") : prefix);
}

void KeyCapture::rememberModifier(UINT bit)
{
    if (!bit) return;
    for (UINT held : modOrder_) {
        if (held == bit) return;   // 长按自动重复：保持第一次按下时的位置
    }
    modOrder_.push_back(bit);
}

void KeyCapture::forgetModifier(UINT bit)
{
    modOrder_.erase(std::remove(modOrder_.begin(), modOrder_.end(), bit), modOrder_.end());
}

std::vector<std::wstring> KeyCapture::orderedModifiers(UINT mods) const
{
    std::vector<UINT> order;
    for (UINT bit : modOrder_) {
        if ((mods & bit) && std::find(order.begin(), order.end(), bit) == order.end())
            order.push_back(bit);
    }
    // 兜底：录制前就按住 / 注入按键这条路径拿不到先后，用 Win 优先的惯例顺序补齐，
    // 这样即使漏了顺序，Win 组合也不会被排成 Alt+Win。
    static const UINT kFallback[] = { MOD_WIN, MOD_CONTROL, MOD_ALT, MOD_SHIFT };
    for (UINT bit : kFallback) {
        if ((mods & bit) && std::find(order.begin(), order.end(), bit) == order.end())
            order.push_back(bit);
    }
    std::vector<std::wstring> out;
    out.reserve(order.size());
    for (UINT bit : order) out.emplace_back(modNameOf(bit));
    return out;
}

std::wstring KeyCapture::joinKeys(const std::vector<std::wstring>& keys)
{
    std::wstring out;
    for (const auto& key : keys) {
        if (!out.empty()) out += L"+";
        out += (key == L"LWin" || key == L"RWin") ? L"Win" : key;
    }
    return out;
}

bool KeyCapture::isModifierKey(const std::wstring& key)
{
    return key == L"Ctrl" || key == L"Alt" || key == L"Shift"
        || key == L"Win" || key == L"LWin" || key == L"RWin";
}

std::wstring KeyCapture::fillMessage(const wchar_t* langKey, const std::wstring& chord,
    const std::wstring& otherLabel)
{
    std::wstring s = Lang::get(langKey);
    auto replaceAll = [](std::wstring& str, const std::wstring& from, const std::wstring& to) {
        size_t pos = 0;
        while ((pos = str.find(from, pos)) != std::wstring::npos) {
            str.replace(pos, from.size(), to);
            pos += to.size();
        }
    };
    replaceAll(s, L"%1", chord);
    replaceAll(s, L"%2", otherLabel);
    return s;
}

UINT KeyCapture::asyncMods()
{
    // 非钩子路径（注入按键 / 钩子没装上）仍然看实时键状态：这些按键没被吞，状态是准的
    UINT mods = 0;
    if (GetAsyncKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
    if (GetAsyncKeyState(VK_MENU) & 0x8000) mods |= MOD_ALT;
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000) mods |= MOD_SHIFT;
    if ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) mods |= MOD_WIN;
    return mods;
}

std::wstring KeyCapture::keyToStr(UINT vkCode)
{
    switch (vkCode) {
    case VK_CONTROL: return L"Ctrl";
    case VK_MENU:    return L"Alt";
    case VK_SHIFT:   return L"Shift";
    case VK_LWIN:    return L"LWin";
    case VK_RWIN:    return L"RWin";
    case VK_CAPITAL: return L"CapsLock";
    // F1-F24 连续：F13-F24 常见于部分键盘 / 小键盘，录制后要能落盘并在 strToKey 里认回来
    case VK_F1: case VK_F2: case VK_F3: case VK_F4: case VK_F5: case VK_F6:
    case VK_F7: case VK_F8: case VK_F9: case VK_F10: case VK_F11: case VK_F12:
    case VK_F13: case VK_F14: case VK_F15: case VK_F16: case VK_F17: case VK_F18:
    case VK_F19: case VK_F20: case VK_F21: case VK_F22: case VK_F23: case VK_F24:
        return L"F" + std::to_wstring(vkCode - VK_F1 + 1);
    case VK_UP: return L"Up"; case VK_DOWN: return L"Down";
    case VK_LEFT: return L"Left"; case VK_RIGHT: return L"Right";
    case VK_RETURN:  return L"Enter";
    case VK_ESCAPE:  return L"Esc";
    case VK_TAB:     return L"Tab";
    case VK_SPACE:   return L"Space";
    case VK_BACK:    return L"Backspace";
    case VK_DELETE:  return L"Delete";
    case VK_INSERT:  return L"Insert";
    case VK_HOME:    return L"Home";
    case VK_END:     return L"End";
    case VK_PRIOR:   return L"PageUp";
    case VK_NEXT:    return L"PageDown";
    case VK_SNAPSHOT:return L"PrintScreen";
    case VK_SCROLL:  return L"ScrollLock";
    case VK_PAUSE:   return L"Pause";
    case VK_NUMLOCK: return L"NumLock";
    // 小键盘符号用 NumXxx 专名：与主键盘的 - = / . 分开，录制按的是哪个键就存哪个
    case VK_MULTIPLY: return L"Num*"; case VK_ADD: return L"NumAdd";
    case VK_SUBTRACT: return L"Num-"; case VK_DIVIDE: return L"Num/";
    case VK_DECIMAL:  return L"Num.";
    default:
        if (vkCode >= 'A' && vkCode <= 'Z') return std::wstring(1, static_cast<wchar_t>(vkCode));
        if (vkCode >= '0' && vkCode <= '9') return std::wstring(1, static_cast<wchar_t>(vkCode));
        if (vkCode >= VK_NUMPAD0 && vkCode <= VK_NUMPAD9)
            return L"Num" + std::to_wstring(vkCode - VK_NUMPAD0);
        if (vkCode == VK_OEM_3 || vkCode == VK_OEM_1 || vkCode == VK_OEM_4 ||
            vkCode == VK_OEM_6 || vkCode == VK_OEM_7 || vkCode == VK_OEM_5 ||
            vkCode == VK_OEM_2 || vkCode == VK_OEM_COMMA || vkCode == VK_OEM_PERIOD ||
            vkCode == VK_OEM_MINUS || vkCode == VK_OEM_PLUS) {
            int result = MapVirtualKeyW(vkCode, MAPVK_VK_TO_CHAR);
            if (result != 0 && !(result & 0x80000000)) {
                wchar_t ch = static_cast<wchar_t>(result & 0xFFFF);
                return std::wstring(1, ch);
            }
        }
        return L"";
    }
}
