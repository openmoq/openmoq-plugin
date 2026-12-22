#pragma once

#include "Codec.hpp"
#include "MOQOutput.hpp"

#include <obs-module.h>

#include <cstddef>
#include <cstdint>
#include <vector>

CMAFPackagerPtr createPackager(const moq_cmaf_packager_cfg_t *cfg, const char *codec);

bool packagePacket(moq_cmaf_packager_t *packager, const TrackCodec *codec, const struct encoder_packet *packet,
		   uint32_t duration, std::vector<uint8_t> &scratch, moq_bytes_t *out);
