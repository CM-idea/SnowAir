#include "pch.h"
#include "FastTextModel.h"
#include "FastText/include/fasttext_lid.h"
#include "../Ocr/PluginPaths.h"
#include <mutex>

namespace {
	std::mutex g_loadMutex;
}

bool FastTextModel::ensureLoaded()
{
	if (ftlid_model_ready()) return true;
	std::lock_guard<std::mutex> lock(g_loadMutex);
	if (ftlid_model_ready()) return true;
	const auto path = PluginPaths::translateRoot() / L"fasttext_lid.bin";
	return ftlid_model_load(path.c_str()) == 0;
}
