#pragma once
// 离线翻译语言包的唯一清单：模型下载（TranslateModelManager）与设置页语言包下拉共用。
// 增删语言包只改这一张表；UI 文案键与下载体积提示也在这里，避免两处手写顺序不一致。

struct TranslatePackPairDef {
	const wchar_t* pairId;
	const wchar_t* dir;      // 相对 kGcsBase 的模型目录
	const wchar_t* stem;     // 文件名里的模型 stem
	bool splitVocab;         // true = src/trg 两份词表；false = 共用 vocab
};

struct TranslatePackDef {
	const wchar_t* id;       // 语言包 id（也是离线目录名）
	const wchar_t* labelKey; // 设置页下拉的文案键
	const wchar_t* sizeHint; // 下载体积提示
	TranslatePackPairDef pairA;
	TranslatePackPairDef pairB;
};

inline constexpr TranslatePackDef kTranslatePacks[] = {
	{ L"zh-en", L"setting.plugLangZhEn", L"83m",
		{ L"zh-en", L"models/zh-en/cjk_icu_base_LQeOIbF7Sbq3XA8lsRPotw/exported", L"zhen", false },
		{ L"en-zh", L"models/en-zh/llmaat_finetune10M_qe8_f2_ByQcSxGXQRqGi-UTxYE43g/exported", L"enzh", true } },
	{ L"zh-Hant", L"setting.plugLangZhHant", L"71m",
		{ L"zh_hant-en", L"models/zh_hant-en/zh_hant_openlid_zh_tw_lr0002_WJi5Ozi7SZWC6hgfD5GhTA/exported", L"zh_hanten", true },
		{ L"en-zh_hant", L"models/en-zh_hant/zh_hant_llmaat_finetune10M_qe8_f2_aQ8azdOMQOSBVjBDOVDIZQ/exported", L"enzh_hant", true } },
	{ L"ru", L"setting.plugLangRu", L"45m",
		{ L"ru-en", L"models/ru-en/spring-2024_QrcdYgbwS7e7xbhtOSdoNQ/exported", L"ruen", false },
		{ L"en-ru", L"models/en-ru/student_base_AYqN3ysXRp2EGkEqeaA5Rg/exported", L"enru", false } },
	{ L"ko", L"setting.plugLangKo", L"94m",
		{ L"ko-en", L"models/ko-en/cjk_icu_base_BnKgBdd0Rzq87oUYN3L9-A/exported", L"koen", false },
		{ L"en-ko", L"models/en-ko/cjk_hplt2_Fzrv_XPwTs6KVNkktUeuOA/exported", L"enko", false } },
	{ L"ja", L"setting.plugLangJa", L"81m",
		{ L"ja-en", L"models/ja-en/cjk_icu_base_U4VUAW3STh-bF0Sr-dX69g/exported", L"jaen", false },
		{ L"en-ja", L"models/en-ja/llmaat_finetune10M_qe8_f2_ApiGGQIwTKuF9i_k3n9Q2Q/exported", L"enja", true } },
	{ L"fr", L"setting.plugLangFr", L"50m",
		{ L"fr-en", L"models/fr-en/retrain_hr_EFgIftH_RrCyzl5gjemVNg/exported", L"fren", false },
		{ L"en-fr", L"models/en-fr/retrain_hr_NLIxDbE1TBGyOTI-zwZagw/exported", L"enfr", false } },
	{ L"es", L"setting.plugLangEs", L"49m",
		{ L"es-en", L"models/es-en/retrain_hr_HbNjJ60BTwmVTbhfFxuduA/exported", L"esen", false },
		{ L"en-es", L"models/en-es/retrain_hr_fix_names_CUAEXUHoQum_cFqh-ZAryw/exported", L"enes", false } },
	{ L"de", L"setting.plugLangDe", L"49m",
		{ L"de-en", L"models/de-en/retrain_hr2_WZOW24i4QJmIib61LeHfwg/exported", L"deen", false },
		{ L"en-de", L"models/en-de/retrain_hr_fix_names_SCgGhxUPQ2WAECHLRtzrMg/exported", L"ende", false } },
	{ L"pt", L"setting.plugLangPt", L"49m",
		{ L"pt-en", L"models/pt-en/retrain_hr_drxrs5bGSsOWvfK9lyZISw/exported", L"pten", false },
		{ L"en-pt", L"models/en-pt/retrain_hr_aVKqP2DxQ7m60IRacm5sRg/exported", L"enpt", false } },
	{ L"it", L"setting.plugLangIt", L"50m",
		{ L"it-en", L"models/it-en/retrain_hr_d1nPDwVeSD6t-HdtWA4xNg/exported", L"iten", false },
		{ L"en-it", L"models/en-it/retrain_hr_fix_names_GPSr_u8PSmC9fOx1ZDCHoA/exported", L"enit", false } },
	{ L"nl", L"setting.plugLangNl", L"49m",
		{ L"nl-en", L"models/nl-en/retrain_hr_JbTCb42HREGvK8d6aOCjFQ/exported", L"nlen", false },
		{ L"en-nl", L"models/en-nl/retrain_hr_fix_names_fR8XhBiBQniIbi4I_ebJ2Q/exported", L"ennl", false } },
	{ L"pl", L"setting.plugLangPl", L"48m",
		{ L"pl-en", L"models/pl-en/retrain_hr_HLLa6ZwsSomB0kyBr7Iz6w/exported", L"plen", false },
		{ L"en-pl", L"models/en-pl/llmaat-newspalm-diverse10m-hymt2_GXfwJfiKQPWt3vZprSkDDA/exported", L"enpl", false } },
	{ L"uk", L"setting.plugLangUk", L"28m",
		{ L"uk-en", L"models/uk-en/spring-2024_WEPBsc-zQWSDn34b5KFscw/exported", L"uken", false },
		{ L"en-uk", L"models/en-uk/spring-2024_J4QWVDPJQdOGbUB0xfzj1Q/exported", L"enuk", false } },
	{ L"tr", L"setting.plugLangTr", L"29m",
		{ L"tr-en", L"models/tr-en/spring-2024_SDD81N6sRu61LOL4xZJc-Q/exported", L"tren", false },
		{ L"en-tr", L"models/en-tr/spring-2024_LiFGeNrEQpKdNlziG2qP_A/exported", L"entr", false } },
	{ L"ar", L"setting.plugLangAr", L"64m",
		{ L"ar-en", L"models/ar-en/experiments-ar-v2.2-split-vocab-aug-nocase_FWFsHyk-SD-j-i9Z-rLj-w/exported", L"aren", false },
		{ L"en-ar", L"models/en-ar/experiments-ar-v2.1-student_C4jFEo1gRkWiAvM13-4hcw/exported", L"enar", false } },
	{ L"vi", L"setting.plugLangVi", L"40m",
		{ L"vi-en", L"models/vi-en/spring-2024_Nc0SHbrgQaiFt4_FmKBXOA/exported", L"vien", false },
		{ L"en-vi", L"models/en-vi/test_prompsit_Ep8JhBQ3QRizDT91JVy8KQ/exported", L"envi", false } },
	{ L"th", L"setting.plugLangTh", L"49m",
		{ L"th-en", L"models/th-en/new-opuscleaner-en-th_aIiNAAZbRny4ODcYGOMlEA/exported", L"then", false },
		{ L"en-th", L"models/en-th/new-opuscleaner-en-th_QgTVSIrdTayM82LkahKJ9Q/exported", L"enth", false } },
	{ L"id", L"setting.plugLangId", L"28m",
		{ L"id-en", L"models/id-en/spring-2024_Yl0wXq-iQE6G9PpA3AQfcg/exported", L"iden", false },
		{ L"en-id", L"models/en-id/spring-2024_bbjDBFoDTNGSUo2if3ET_A/exported", L"enid", false } },
	{ L"ms", L"setting.plugLangMs", L"29m",
		{ L"ms-en", L"models/ms-en/h1-2025_afzwIUAqQRWx5PtvozOHnw/exported", L"msen", false },
		{ L"en-ms", L"models/en-ms/h1-2025_Ba76abX1Qtums6Vbv95tzg/exported", L"enms", false } },
	{ L"fa", L"setting.plugLangFa", L"29m",
		{ L"fa-en", L"models/fa-en/h1-2025_dyvKzoMQToKWHx7bbP-TtQ/exported", L"faen", false },
		{ L"en-fa", L"models/en-fa/h1-2025_c_TYU1BOTByxOnnkAunO7g/exported", L"enfa", false } },
	{ L"hi", L"setting.plugLangHi", L"29m",
		{ L"hi-en", L"models/hi-en/h1-2025_IcUQD-GbSJWB6WV08oDoEw/exported", L"hien", false },
		{ L"en-hi", L"models/en-hi/h1-2025_KoJuCNf_Q42R2Bz6j2jlOQ/exported", L"enhi", false } },
	{ L"cs", L"setting.plugLangCs", L"49m",
		{ L"cs-en", L"models/cs-en/retrain_hr_EwWhUov8TP6D_oolATvbUA/exported", L"csen", false },
		{ L"en-cs", L"models/en-cs/retrain_hr_F_JF0vqvSjSwn3caQQcicA/exported", L"encs", false } },
	{ L"sv", L"setting.plugLangSv", L"29m",
		{ L"sv-en", L"models/sv-en/spring-2024_ObaRXwXeSW6HA_-J5_dE-g/exported", L"sven", false },
		{ L"en-sv", L"models/en-sv/spring-2024_bQQme71PS4eZRDl3NM-kgA/exported", L"ensv", false } },
	{ L"da", L"setting.plugLangDa", L"28m",
		{ L"da-en", L"models/da-en/spring-2024_U1vVpsWWT-K4L9pRfP1K1g/exported", L"daen", false },
		{ L"en-da", L"models/en-da/spring-2024_XUm0Ij8WSfabkKeKA_Xv_g/exported", L"enda", false } },
	{ L"fi", L"setting.plugLangFi", L"48m",
		{ L"fi-en", L"models/fi-en/retrain_hr_C7-zSzS7Tm6zkOfVP7k0Gw/exported", L"fien", false },
		{ L"en-fi", L"models/en-fi/retrain_hr_b45LsGaNQFyDRhHAvBbKrA/exported", L"enfi", false } },
	{ L"no", L"setting.plugLangNo", L"30m",
		{ L"no-en", L"models/no-en/h1-2025_YKogHXi6Q4es3P7fEWEaBw/exported", L"noen", false },
		{ L"en-no", L"models/en-no/h1-2025_A0d8NsivR6Szy2dI4Nz6FQ/exported", L"enno", false } },
	{ L"el", L"setting.plugLangEl", L"28m",
		{ L"el-en", L"models/el-en/spring-2024_RJucgx7LRMKB9E4oSSzdtA/exported", L"elen", false },
		{ L"en-el", L"models/en-el/spring-2024_Y3ThG3XkTxG4ROUQK2LpVg/exported", L"enel", false } },
	{ L"he", L"setting.plugLangHe", L"29m",
		{ L"he-en", L"models/he-en/h1-2025_IZKPrf3xQaKu56F3zmH0cw/exported", L"heen", false },
		{ L"en-he", L"models/en-he/h1-2025_QtanzRiDRISacRVw4WzWYQ/exported", L"enhe", false } },
	{ L"hu", L"setting.plugLangHu", L"40m",
		{ L"hu-en", L"models/hu-en/andre_xxxxxxxxRxSxxxxxxxxxxA/exported", L"huen", false },
		{ L"en-hu", L"models/en-hu/retrain_hr_fix_names_PSV5Wi7vRpaDM0sCqetdIw/exported", L"enhu", false } },
	{ L"ro", L"setting.plugLangRo", L"28m",
		{ L"ro-en", L"models/ro-en/spring-2024_RwH0W_MDRK2BmZA6VzAmBg/exported", L"roen", false },
		{ L"en-ro", L"models/en-ro/spring-2024_Ov3G4D_DRJa-4qTlILkPhg/exported", L"enro", false } },
};

inline constexpr int kTranslatePackCount = (int)(sizeof(kTranslatePacks) / sizeof(kTranslatePacks[0]));
