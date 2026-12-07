#pragma once

// 分类图标选择层用的常用 emoji（按组排列）。
// 每组配一个语言资源 key 作为分组标题；「禁止/无图标」不在这里，由选择层单独排第一个。
namespace ClipEmoji
{
	struct Group
	{
		const wchar_t* langKey;
		const wchar_t* const* items;
		int count;
	};

	inline constexpr const wchar_t* kFaces[] = {
		L"🙂", L"🙃", L"😉", L"😊", L"😇", L"🥰", L"😍", L"🤩",
		L"😘", L"😋", L"😛", L"😜", L"🤪", L"😝", L"🤑", L"🤗",
		L"🤭", L"🤫", L"🤔", L"🤐", L"🤨", L"😐", L"😑", L"😶",
		L"😏", L"😒", L"🙄", L"😬", L"🤥", L"😌", L"😔", L"😪",
		L"🤤", L"😴", L"😷", L"🤒", L"🤕", L"🤢", L"🤮", L"🤧",
		L"🥵", L"🥶", L"🥴", L"😵", L"🤯", L"🤠", L"🥳", L"😎",
		L"🤓", L"🧐", L"😕", L"😟", L"🙁", L"😮", L"😯", L"😲",
		L"😳", L"🥺", L"😨", L"😰", L"😥", L"😢", L"😭", L"😱",
		L"😖", L"😣", L"😞", L"😓", L"😩", L"😫", L"🥱", L"😤",
		L"😡", L"😠", L"🤬", L"😈", L"👿", L"💀", L"💩", L"🤡",
		L"👻", L"👽", L"🤖",
	};

	inline constexpr const wchar_t* kPeople[] = {
		L"👋", L"🤚", L"🖐️", L"✋", L"🖖", L"👌", L"🤌", L"🤏",
		L"✌️", L"🤞", L"🤟", L"🤘", L"🤙", L"👈", L"👉", L"👆",
		L"👇", L"☝️", L"👍", L"👎", L"✊", L"👊", L"🤛", L"🤜",
		L"👏", L"🙌", L"👐", L"🤲", L"🤝", L"🙏", L"✍️", L"💅",
		L"🤳", L"💪", L"👀", L"👁️", L"👄", L"👶", L"👦", L"👧",
		L"🧑", L"👨", L"👩", L"🧓", L"👴", L"👵", L"🙈", L"🙉",
		L"🙊",
	};

	inline constexpr const wchar_t* kNature[] = {
		L"🐶", L"🐱", L"🐭", L"🐹", L"🐰", L"🦊", L"🐻", L"🐼",
		L"🐨", L"🐯", L"🦁", L"🐮", L"🐷", L"🐸", L"🐵", L"🐔",
		L"🐧", L"🐦", L"🐤", L"🦆", L"🦅", L"🦉", L"🐺", L"🐗",
		L"🐴", L"🦄", L"🐝", L"🐛", L"🦋", L"🐌", L"🐞", L"🐢",
		L"🐍", L"🦎", L"🐙", L"🦑", L"🦐", L"🦀", L"🐡", L"🐠",
		L"🐟", L"🐬", L"🐳", L"🐋", L"🦈", L"🌵", L"🎄", L"🌲",
		L"🌳", L"🌴", L"🌱", L"🌿", L"🍀", L"🌷", L"🌹", L"🥀",
		L"🌺", L"🌸", L"🌼", L"🌻", L"🌞", L"🌙", L"⭐", L"🌟",
		L"✨", L"⚡", L"🔥", L"🌈", L"☁️", L"⛅", L"☀️", L"🌧️",
		L"⛈️", L"❄️", L"☃️", L"🌊",
	};

	inline constexpr const wchar_t* kFood[] = {
		L"🍎", L"🍐", L"🍊", L"🍋", L"🍌", L"🍉", L"🍇", L"🍓",
		L"🍈", L"🍒", L"🍑", L"🥭", L"🍍", L"🥥", L"🥝", L"🍅",
		L"🥑", L"🍆", L"🥔", L"🥕", L"🌽", L"🌶️", L"🥒", L"🥬",
		L"🥦", L"🍄", L"🥜", L"🍞", L"🥐", L"🥖", L"🥨", L"🧀",
		L"🥚", L"🍳", L"🥞", L"🧇", L"🥓", L"🍔", L"🍟", L"🍕",
		L"🌭", L"🥪", L"🌮", L"🌯", L"🥙", L"🍜", L"🍝", L"🍣",
		L"🍱", L"🍤", L"🍚", L"🍙", L"🍘", L"🍥", L"🥠", L"🍢",
		L"🍡", L"🍧", L"🍨", L"🍦", L"🍰", L"🎂", L"🍮", L"🍭",
		L"🍬", L"🍫", L"🍿", L"🍩", L"🍪", L"☕", L"🍵", L"🧃",
		L"🥤", L"🍶", L"🍺", L"🍻", L"🥂", L"🍷", L"🥃", L"🍸",
		L"🍹",
	};

	inline constexpr const wchar_t* kObjects[] = {
		L"📱", L"💻", L"⌨️", L"🖥️", L"🖨️", L"🖱️", L"💾", L"💿",
		L"📀", L"🎥", L"📷", L"📸", L"📹", L"📼", L"🔍", L"🔎",
		L"💡", L"🔦", L"🏮", L"📔", L"📕", L"📗", L"📘", L"📙",
		L"📚", L"📖", L"🔖", L"🧷", L"📌", L"📍", L"✂️", L"🗑️",
		L"🔒", L"🔓", L"🔑", L"🔨", L"🔧", L"🔩", L"⚙️", L"🧲",
		L"💣", L"🧨", L"🛡️", L"🔮", L"📦", L"📫", L"📮", L"📝",
		L"✏️", L"🖊️", L"🖌️", L"🖍️", L"📎", L"📏", L"📐", L"🗂️",
		L"📁", L"📂", L"🗓️", L"📅", L"📆", L"🗒️", L"📊", L"📈",
		L"📉",
	};

	inline constexpr const wchar_t* kSymbols[] = {
		L"❤️", L"🧡", L"💛", L"💚", L"💙", L"💜", L"🖤", L"🤍",
		L"🤎", L"💔", L"❣️", L"💕", L"💞", L"💓", L"💗", L"💖",
		L"💘", L"💝", L"💟", L"☮️", L"✝️", L"☪️", L"🕉️", L"☸️",
		L"✡️", L"🔯", L"🕎", L"☯️", L"☦️", L"🛐", L"⛎", L"♈",
		L"♉", L"♊", L"♋", L"♌", L"♍", L"♎", L"♏", L"♐",
		L"♑", L"♒", L"♓", L"⚛️", L"✅", L"❌", L"❎", L"✔️",
		L"☑️", L"🔘", L"🔴", L"🟠", L"🟡", L"🟢", L"🔵", L"🟣",
		L"⚫", L"⚪", L"🟤", L"🔺", L"🔻", L"🔸", L"🔹", L"🔶",
		L"🔷", L"🔳", L"🔲", L"▪️", L"▫️", L"◾", L"◽", L"◼️",
		L"◻️", L"🟥", L"🟧", L"🟨", L"🟩", L"🟦", L"🟪", L"⬛",
		L"⬜", L"🟫", L"🔔", L"🔕", L"📢", L"📣", L"💬", L"💭",
		L"♠️", L"♥️", L"♦️", L"♣️", L"🃏", L"🀄", L"🎴",
	};

	inline constexpr Group kGroups[] = {
		{ L"clip.emojiFaces", kFaces, (int)(sizeof(kFaces) / sizeof(kFaces[0])) },
		{ L"clip.emojiPeople", kPeople, (int)(sizeof(kPeople) / sizeof(kPeople[0])) },
		{ L"clip.emojiNature", kNature, (int)(sizeof(kNature) / sizeof(kNature[0])) },
		{ L"clip.emojiFood", kFood, (int)(sizeof(kFood) / sizeof(kFood[0])) },
		{ L"clip.emojiObjects", kObjects, (int)(sizeof(kObjects) / sizeof(kObjects[0])) },
		{ L"clip.emojiSymbols", kSymbols, (int)(sizeof(kSymbols) / sizeof(kSymbols[0])) },
	};
	inline constexpr int kGroupCount = (int)(sizeof(kGroups) / sizeof(kGroups[0]));
}
