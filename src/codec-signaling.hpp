#pragma once

#include "codec.hpp"

#include <moq/codec_signaling.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

inline std::vector<uint8_t> buildInitData(const char *codec, const uint8_t *src, size_t len)
{
	const TrackCodec *tc = resolveTrackCodec(codec);
	if (!tc || !src || len == 0) {
		return {};
	}

	moq_codec_init_data_cfg_t cfg = {};
	moq_codec_init_data_cfg_init(&cfg);
	cfg.source_format = tc->sourceFormat;
	cfg.source = {src, len};

	size_t need = 0;
	moq_result_t r = moq_codec_init_data_build(&cfg, nullptr, 0, &need);
	if ((r != MOQ_ERR_BUFFER && r != MOQ_OK) || need == 0) {
		return {};
	}

	std::vector<uint8_t> initData(need);
	if (moq_codec_init_data_build(&cfg, initData.data(), initData.size(), &need) != MOQ_OK) {
		return {};
	}

	initData.resize(need);
	return initData;
}

inline std::string buildCodecString(const char *codec, const std::vector<uint8_t> &initData)
{
	const TrackCodec *tc = resolveTrackCodec(codec);
	if (!tc) {
		return {};
	}

	moq_codec_string_cfg_t cfg = {};
	moq_codec_string_cfg_init(&cfg);
	cfg.config_format = tc->configFormat;
	cfg.sample_entry = moq_bytes_cstr(tc->sampleEntry);
	cfg.has_mp4_object_type_indication = tc->hasObjectTypeIndication;
	cfg.mp4_object_type_indication = tc->objectTypeIndication;
	cfg.decoder_config = {initData.data(), initData.size()};

	std::array<uint8_t, 64> buf{};
	size_t need = 0;
	if (moq_codec_string_format(&cfg, buf.data(), buf.size(), &need) == MOQ_OK) {
		return std::string(reinterpret_cast<const char *>(buf.data()), need);
	}

	return {};
}
