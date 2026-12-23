#pragma once
#include <obs-module.h>

#include <cstdint>
#include <string>
#include <vector>

struct ExtraCanvasInfo {
	std::string name;
	video_t *video = nullptr;
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t fpsNum = 0;
	uint32_t fpsDen = 1;
};

struct ExtraCanvasEntry {
	std::string name;
	std::string uuid;
};

std::vector<ExtraCanvasEntry> extraCanvasList();

bool extraCanvasResolve(const char *uuid, ExtraCanvasInfo *info);
