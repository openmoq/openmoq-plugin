#include "MOQOutput.hpp"

#include "Codec.hpp"
#include "CodecSignaling.hpp"
#include "ExtraCanvas.hpp"
#include "MOQCMAF.hpp"
#include "MOQService.hpp"

#include <obs-avc.h>
#include <obs-hevc.h>
#include <obs.hpp>
#include <util/platform.h>

#include <moq/rcbuf.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <string_view>

constexpr uint32_t kVideoTimescale = 1000000;
constexpr uint64_t kMOQHandshakeTimeoutUs = 5000000;

constexpr uint32_t kCMAFVideoTimescale = 90000;

constexpr uint64_t kAudioGroupFramesMax = 1024;
constexpr uint64_t kAudioGroupDefaultSec = 1;

constexpr uint8_t kAudioPublisherPriority = 64;
constexpr uint8_t kVideoPublisherPriority = 128;

constexpr size_t kMainEncoderIdx = 0;
constexpr size_t kFirstExtraEncoderIdx = 1;

MOQOutput::MOQOutput(obs_data_t *settings, obs_output_t *output) : output_(output)
{
	blog(LOG_INFO, "[obs-moq] output created");
}

MOQOutput::~MOQOutput()
{
	blog(LOG_INFO, "[obs-moq] output destroying");
	stop(false);

	std::lock_guard<std::mutex> lock(startStopMutex_);
	if (startStopThread_.joinable()) {
		startStopThread_.join();
	}
}

constexpr size_t kMaxNamespaceFields = 32;

namespace {
bool isNamespaceLiteral(int c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

int namespaceHexDigit(int c)
{
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}
	return -1;
}

bool decodeNamespaceField(char *field, size_t &len, std::string &error)
{
	std::array<char, 64> msg{};
	size_t in = 0;
	size_t out = 0;

	while (in < len) {
		int c = static_cast<unsigned char>(field[in]);

		if (isNamespaceLiteral(c)) {
			field[out++] = field[in++];
			continue;
		}
		if (c != '.') {
			if (c > ' ' && c < 0x7f) {
				snprintf(msg.data(), msg.size(), "write '%c' as .%02x", c, c);
			} else {
				snprintf(msg.data(), msg.size(), "write byte 0x%02x as .%02x", c, c);
			}
			error = msg.data();
			return false;
		}

		int hi = in + 1 < len ? namespaceHexDigit(static_cast<unsigned char>(field[in + 1])) : -1;
		int lo = hi < 0 || in + 2 >= len ? -1 : namespaceHexDigit(static_cast<unsigned char>(field[in + 2]));
		if (lo < 0) {
			error = "'.' must be followed by two lowercase hex digits";
			return false;
		}

		c = hi << 4 | lo;
		if (isNamespaceLiteral(c)) {
			snprintf(msg.data(), msg.size(), "write .%c%c as '%c'", field[in + 1], field[in + 2], c);
			error = msg.data();
			return false;
		}
		field[out++] = static_cast<char>(c);
		in += 3;
	}
	len = out;
	return true;
}
} // namespace

bool MOQOutput::splitNamespace(std::string &error)
{
	nsBytes_.clear();
	char *base = streamKey_.data();
	size_t start = 0;
	for (size_t i = 0; i <= streamKey_.size(); ++i) {
		bool sep = (i == streamKey_.size()) || streamKey_[i] == '-';
		if (sep) {
			if (i > start) {
				if (nsBytes_.size() == kMaxNamespaceFields) {
					error = "more than " + std::to_string(kMaxNamespaceFields) + " fields";
					return false;
				}
				size_t len = i - start;
				if (!decodeNamespaceField(base + start, len, error)) {
					return false;
				}
				nsBytes_.push_back({reinterpret_cast<const uint8_t *>(base + start), len});
			}
			start = i + 1;
		}
	}
	if (nsBytes_.empty()) {
		error = "no fields";
		return false;
	}
	namespaceVal_.parts = nsBytes_.data();
	namespaceVal_.count = nsBytes_.size();
	return true;
}

bool MOQOutput::loadVideoEncoderSettings(MOQVideoTrack &vt)
{
	obs_encoder_t *venc = obs_output_get_video_encoder2(output_, vt.encoderIdx);
	if (!venc) {
		blog(LOG_WARNING, "[obs-moq] no video encoder assigned at index %zu", vt.encoderIdx);
		obs_output_set_last_error(output_, obs_module_text("Error.NoVideoEncoder"));
		return false;
	}

	OBSDataAutoRelease settings = obs_encoder_get_settings(venc);
	vt.conf.bitrate = static_cast<uint64_t>(obs_data_get_int(settings, "bitrate")) * 1000;
	vt.conf.keyintSec = static_cast<uint32_t>(obs_data_get_int(settings, "keyint_sec"));

	const char *codec = obs_encoder_get_codec(venc);
	vt.conf.videoWidth = obs_encoder_get_width(venc);
	vt.conf.videoHeight = obs_encoder_get_height(venc);

	const struct video_output_info *voi = video_output_get_info(obs_encoder_video(venc));
	if (!voi) {
		blog(LOG_WARNING, "[obs-moq] video encoder at index %zu has no video", vt.encoderIdx);
		obs_output_set_last_error(output_, obs_module_text("Error.NoVideoEncoder"));
		return false;
	}
	vt.conf.fpsNum = voi->fps_num;
	vt.conf.fpsDen = voi->fps_den;

	uint8_t *extra = nullptr;
	size_t extraSize = 0;
	obs_encoder_get_extra_data(venc, &extra, &extraSize);
	vt.initData = buildInitData(codec, extra, extraSize);
	vt.codec = buildCodecString(codec, vt.initData);
	vt.trackCodec = resolveTrackCodec(codec);
	return true;
}

bool MOQOutput::loadAudioEncoderSettings()
{
	obs_encoder_t *aenc = obs_output_get_audio_encoder(output_, 0);
	if (!aenc) {
		blog(LOG_WARNING, "[obs-moq] no audio encoder assigned");
		obs_output_set_last_error(output_, obs_module_text("Error.NoAudioEncoder"));
		return false;
	}

	OBSDataAutoRelease settings = obs_encoder_get_settings(aenc);
	audioConf_.bitrate = static_cast<uint64_t>(obs_data_get_int(settings, "bitrate")) * 1000;
	audio_t *audio = obs_encoder_audio(aenc);
	audioConf_.samplerate = obs_encoder_get_sample_rate(aenc);
	audioConf_.channelCount = static_cast<uint32_t>(audio_output_get_channels(audio));
	audioConf_.channels = std::to_string(audioConf_.channelCount);

	const char *codec = obs_encoder_get_codec(aenc);

	uint8_t *extra = nullptr;
	size_t extraSize = 0;
	obs_encoder_get_extra_data(aenc, &extra, &extraSize);
	audioInitData_ = buildInitData(codec, extra, extraSize);
	locAudioInitData_.assign(extra, extra + extraSize);
	audioCodec_ = buildCodecString(codec, audioInitData_);
	audioTrackCodec_ = resolveTrackCodec(codec);

	resolveAudioGroupFrames(aenc);

	return true;
}

void MOQOutput::resolveAudioGroupFrames(obs_encoder_t *aenc)
{
	const size_t frameSize = obs_encoder_get_frame_size(aenc);
	audioConf_.frameSize = static_cast<uint32_t>(frameSize);
	const uint32_t keyintSec = videoTracks_.empty() ? 0 : videoTracks_.front().conf.keyintSec;
	const uint64_t groupSec = keyintSec ? keyintSec : kAudioGroupDefaultSec;
	audioGroupFrames_ = 1;
	if (frameSize > 0 && audioConf_.samplerate > 0) {
		audioGroupFrames_ = static_cast<uint32_t>(std::clamp<uint64_t>(
			(groupSec * audioConf_.samplerate + frameSize / 2) / frameSize, 1, kAudioGroupFramesMax));
	}
}

bool MOQOutput::loadEndpointSettings(obs_service_t *service)
{
	OBSDataAutoRelease resolved = obs_service_defaults(obs_service_get_type(service));
	if (!resolved) {
		return false;
	}

	OBSDataAutoRelease settings = obs_service_get_settings(service);
	obs_data_apply(resolved, settings);

	endpointConf_.skipTlsVerify = obs_data_get_bool(resolved, kSettingSkipTlsVerify);
	endpointConf_.draftVersion = static_cast<moq_version_t>(obs_data_get_int(resolved, kSettingDraftVersion));

	return true;
}

void MOQOutput::loadContainerSettings(obs_service_t *service)
{
	OBSDataAutoRelease settings = obs_service_get_settings(service);
	isCMAFEnabled_ = std::string_view{obs_data_get_string(settings, kSettingContainer)} == kContainerCMAF;

	const std::string_view revisionName{obs_data_get_string(settings, kSettingMsfRevision)};
	const std::vector<moq_msf_revision_t> revisions = supportedMsfRevisions();
	auto match = std::find_if(revisions.begin(), revisions.end(), [revisionName](moq_msf_revision_t revision) {
		return std::string_view{moq_msf_revision_name(revision)} == revisionName;
	});

	msfRevision_ = match != revisions.end() ? *match : revisions.front();
}

bool MOQOutput::initCMAFVideoPackager(MOQVideoTrack &vt)
{
	if (!vt.trackCodec) {
		blog(LOG_WARNING, "[obs-moq] CMAF: unsupported video codec");
		obs_output_set_last_error(output_, obs_module_text("Error.NoVideoEncoder"));
		return false;
	}

	moq_cmaf_packager_cfg_t cfg = {};
	moq_cmaf_packager_cfg_init(&cfg);
	cfg.sample_entry = vt.trackCodec->cmafEntry;
	cfg.sample_format = vt.trackCodec->cmafFormat;
	cfg.codec_config = {vt.initData.data(), vt.initData.size()};
	cfg.timescale = kCMAFVideoTimescale;
	cfg.width = vt.conf.videoWidth;
	cfg.height = vt.conf.videoHeight;
	// pts/dts advance by fps_den per frame, so they are already in 1/fps_num units.
	cfg.source_timebase_num = 1;
	cfg.source_timebase_den = vt.conf.fpsNum;
	cfg.rebase_timestamps = true;

	vt.sampleDuration = vt.conf.fpsNum ? static_cast<uint32_t>(static_cast<uint64_t>(kCMAFVideoTimescale) *
								   vt.conf.fpsDen / vt.conf.fpsNum)
					   : 0;
	if (vt.sampleDuration == 0) {
		vt.sampleDuration = 1;
	}

	vt.packager = createPackager(&cfg, vt.trackCodec->sampleEntry);
	if (!vt.packager) {
		obs_output_set_last_error(output_, obs_module_text("Error.NoVideoEncoder"));
		return false;
	}
	return true;
}

bool MOQOutput::initCMAFAudioPackager()
{
	if (!audioTrackCodec_) {
		blog(LOG_WARNING, "[obs-moq] CMAF: unsupported audio codec");
		obs_output_set_last_error(output_, obs_module_text("Error.NoAudioEncoder"));
		return false;
	}

	moq_cmaf_packager_cfg_t cfg = {};
	moq_cmaf_packager_cfg_init(&cfg);
	if (audioConf_.frameSize == 0) {
		blog(LOG_WARNING, "[obs-moq] CMAF: the audio encoder does not report a frame size");
		obs_output_set_last_error(output_, obs_module_text("Error.NoAudioEncoder"));
		return false;
	}

	cfg.sample_entry = audioTrackCodec_->cmafEntry;
	cfg.sample_format = audioTrackCodec_->cmafFormat;
	cfg.codec_config = {audioInitData_.data(), audioInitData_.size()};
	cfg.timescale = 0;
	cfg.samplerate = audioConf_.samplerate;
	cfg.channel_count = audioConf_.channelCount;
	cfg.avg_bitrate = static_cast<uint32_t>(audioConf_.bitrate);
	cfg.rebase_timestamps = true;

	audioPackager_ = createPackager(&cfg, audioTrackCodec_->sampleEntry);
	if (!audioPackager_) {
		obs_output_set_last_error(output_, obs_module_text("Error.NoAudioEncoder"));
		return false;
	}
	return true;
}

namespace {
std::vector<std::string> readExtraCanvasUuids(obs_service_t *service)
{
	std::vector<std::string> uuids;
	if (!service) {
		return uuids;
	}

	OBSDataAutoRelease settings = obs_service_get_settings(service);
	if (!settings) {
		return uuids;
	}

	for (const ExtraCanvasEntry &entry : extraCanvasList()) {
		if (obs_data_get_bool(settings, extraCanvasSettingKey(entry.uuid).c_str())) {
			uuids.push_back(entry.uuid);
		}
	}

	const std::vector<std::string> unavailable = unavailableExtraCanvases(settings);
	uuids.insert(uuids.end(), unavailable.begin(), unavailable.end());
	return uuids;
}
} // namespace

bool MOQOutput::setupExtraVideo(const std::vector<std::string> &canvasUuids)
{
	const size_t maxExtra = MAX_OUTPUT_VIDEO_ENCODERS - kFirstExtraEncoderIdx;
	if (canvasUuids.size() > maxExtra) {
		blog(LOG_WARNING, "[obs-moq] %zu extra canvases selected, an output fits at most %zu",
		     canvasUuids.size(), maxExtra);
		obs_output_set_last_error(output_, obs_module_text("Error.TooManyExtraCanvases"));
		return false;
	}

	std::vector<ExtraCanvasInfo> canvases;
	for (const std::string &uuid : canvasUuids) {
		ExtraCanvasInfo canvas;
		if (!extraCanvasResolve(uuid.c_str(), &canvas)) {
			blog(LOG_WARNING, "[obs-moq] the configured extra canvas %s could not be resolved",
			     uuid.c_str());
			obs_output_set_last_error(output_, obs_module_text("Error.NoExtraCanvas"));
			return false;
		}
		canvases.push_back(canvas);
	}

	obs_encoder_t *mainEncoder = obs_output_get_video_encoder(output_);
	if (!mainEncoder) {
		blog(LOG_WARNING, "[obs-moq] no video encoder assigned");
		obs_output_set_last_error(output_, obs_module_text("Error.NoVideoEncoder"));
		return false;
	}

	const char *encId = obs_encoder_get_id(mainEncoder);
	OBSDataAutoRelease settings = obs_encoder_get_settings(mainEncoder);

	for (const ExtraCanvasInfo &canvas : canvases) {
		const size_t encoderIdx = kFirstExtraEncoderIdx + extraEncoders_.size();
		const std::string name = "moq_extra_video_" + std::to_string(encoderIdx);
		obs_encoder_t *venc = obs_video_encoder_create(encId, name.c_str(), settings, nullptr);
		if (!venc) {
			blog(LOG_WARNING, "[obs-moq] failed to create the extra video encoder '%s'", encId);
			obs_output_set_last_error(output_, obs_module_text("Error.NoVideoEncoder"));
			return false;
		}

		obs_encoder_set_video(venc, canvas.video);
		extraEncoders_.push_back(venc);
		extraCanvasNames_.push_back(canvas.name);
	}

	for (size_t i = 0; i < extraEncoders_.size(); i++) {
		const size_t encoderIdx = kFirstExtraEncoderIdx + i;
		obs_output_set_video_encoder2(output_, extraEncoders_[i], encoderIdx);

		blog(LOG_INFO, "[obs-moq] extra canvas %ux%u @ %.3f fps attached to encoder slot %zu (cloned '%s')",
		     canvases[i].width, canvases[i].height,
		     static_cast<double>(canvases[i].fpsNum) / static_cast<double>(canvases[i].fpsDen), encoderIdx,
		     encId);
	}
	return true;
}

void MOQOutput::releaseExtraVideo()
{
	if (!obs_output_active(output_)) {
		for (size_t idx = kFirstExtraEncoderIdx; idx < MAX_OUTPUT_VIDEO_ENCODERS; idx++) {
			obs_output_set_video_encoder2(output_, nullptr, idx);
		}
	}

	for (obs_encoder_t *venc : extraEncoders_) {
		obs_encoder_release(venc);
	}
	extraEncoders_.clear();
	extraCanvasNames_.clear();
}

obs_encoder_group_t *MOQOutput::createEncoderGroup()
{
	if (extraEncoders_.empty()) {
		return nullptr;
	}

	// Attempt to coordinate the encoders startup
	obs_encoder_group_t *group = obs_encoder_group_create();
	if (!group) {
		return nullptr;
	}

	if (!obs_encoder_set_group(obs_output_get_video_encoder(output_), group)) {
		blog(LOG_WARNING, "[obs-moq] main encoder could not join the group; "
				  "canvas start times will not be aligned");
	}
	for (obs_encoder_t *venc : extraEncoders_) {
		obs_encoder_set_group(venc, group);
	}
	return group;
}

namespace {
std::string videoTrackName(size_t encoderIdx, const VideoConfig &conf)
{
	const std::string role = encoderIdx == kMainEncoderIdx ? "video_main_"
							       : "video_extra" + std::to_string(encoderIdx) + "_";
	return role + std::to_string(conf.videoWidth) + "x" + std::to_string(conf.videoHeight);
}

void logVideoTrack(const MOQVideoTrack &vt)
{
	const std::string altGroupStr{vt.hasAltGroup ? std::to_string(vt.altGroup) : "none"};

	blog(LOG_INFO, "[obs-moq] video track '%s' from encoder slot %zu (%ux%u, altGroup %s, label '%s')",
	     vt.name.c_str(), vt.encoderIdx, vt.conf.videoWidth, vt.conf.videoHeight, altGroupStr.c_str(),
	     vt.label.c_str());
}
} // namespace

bool MOQOutput::addVideoTrack(size_t encoderIdx, bool multitrack, const std::string &label)
{
	MOQVideoTrack vt;
	vt.encoderIdx = encoderIdx;

	if (!loadVideoEncoderSettings(vt)) {
		return false;
	}

	if (multitrack) {
		vt.name = videoTrackName(encoderIdx, vt.conf);
		vt.hasAltGroup = true;
		vt.altGroup = static_cast<int>(encoderIdx) + 1;
		vt.label = label;
	} else {
		vt.name = "video";
	}

	logVideoTrack(vt);
	videoTracks_.push_back(std::move(vt));
	return true;
}

bool MOQOutput::loadVideoTracks()
{
	videoTracks_.clear();

	const bool multitrack = !extraEncoders_.empty();

	OBSCanvasAutoRelease mainCanvas = obs_get_main_canvas();
	const char *mainCanvasName = mainCanvas ? obs_canvas_get_name(mainCanvas) : nullptr;

	if (!addVideoTrack(kMainEncoderIdx, multitrack, mainCanvasName ? mainCanvasName : "")) {
		return false;
	}
	for (size_t i = 0; i < extraEncoders_.size(); i++) {
		if (!addVideoTrack(kFirstExtraEncoderIdx + i, multitrack, extraCanvasNames_[i])) {
			return false;
		}
	}

	return !videoTracks_.empty();
}

bool MOQOutput::resolveServiceConfig()
{
	url_.clear();
	streamKey_.clear();

	obs_service_t *service = obs_output_get_service(output_);
	if (!service) {
		return false;
	}

	if (!loadEndpointSettings(service)) {
		return false;
	}

	loadContainerSettings(service);

	const char *server = obs_service_get_connect_info(service, OBS_SERVICE_CONNECT_INFO_SERVER_URL);
	if (server && *server) {
		url_ = server;
		blog(LOG_INFO, "[obs-moq] using URL from service: %s", url_.c_str());
	} else {
		blog(LOG_WARNING, "[obs-moq] no relay URL configured in the service");
		obs_output_set_last_error(output_, obs_module_text("Error.NoURL"));
		return false;
	}

	const char *key = obs_service_get_connect_info(service, OBS_SERVICE_CONNECT_INFO_STREAM_KEY);
	if (key && *key) {
		streamKey_ = key;
	} else {
		blog(LOG_WARNING, "[obs-moq] no stream key configured in the service");
		obs_output_set_last_error(output_, obs_module_text("Error.NoKey"));
		return false;
	}

	std::string nsError;
	if (!splitNamespace(nsError)) {
		blog(LOG_WARNING, "[obs-moq] invalid namespace '%s': %s", key, nsError.c_str());
		std::string message{obs_module_text("Error.InvalidNamespace")};
		message += " (" + nsError + ")";
		obs_output_set_last_error(output_, message.c_str());
		return false;
	}

	return true;
}

moq_media_track_t *MOQOutput::createVideoTrack(MOQVideoTrack &vt, moq_media_sender_t *newSender)
{
	moq_media_track_cfg_t tcfg = {};
	moq_media_track_cfg_init(&tcfg);
	tcfg.name = {reinterpret_cast<const uint8_t *>(vt.name.c_str()), vt.name.size()};
	tcfg.media_type = MOQ_MEDIA_TYPE_VIDEO;
	tcfg.packaging = isCMAFEnabled_ ? MOQ_MEDIA_PACKAGING_CMAF : MOQ_MEDIA_PACKAGING_RAW;
	tcfg.codec = {reinterpret_cast<const uint8_t *>(vt.codec.c_str()), vt.codec.size()};

	if (isCMAFEnabled_) {
		if (!initCMAFVideoPackager(vt)) {
			return nullptr;
		}

		tcfg.init_data = moq_cmaf_packager_init_segment(vt.packager.get());
		tcfg.timescale = moq_cmaf_packager_timescale(vt.packager.get());
	} else {
		tcfg.init_data = {vt.initData.data(), vt.initData.size()};
		tcfg.timescale = kVideoTimescale;
	}

	tcfg.is_live = true;
	tcfg.width = vt.conf.videoWidth;
	tcfg.height = vt.conf.videoHeight;
	tcfg.framerate_millis = vt.conf.fpsNum * 1000 / vt.conf.fpsDen;
	tcfg.bitrate = vt.conf.bitrate;
	tcfg.has_alt_group = vt.hasAltGroup;
	tcfg.alt_group = vt.altGroup;
	if (!vt.label.empty()) {
		tcfg.has_label = true;
		tcfg.label = {reinterpret_cast<const uint8_t *>(vt.label.c_str()), vt.label.size()};
	}
	tcfg.has_publisher_priority = true;
	tcfg.publisher_priority = kVideoPublisherPriority;

	moq_media_track_t *newTrack = nullptr;
	moq_result_t result = moq_media_sender_add_track(newSender, &tcfg, &newTrack);
	if (result != MOQ_OK) {
		return nullptr;
	}

	return newTrack;
}

moq_media_track_t *MOQOutput::createVideoTrackFromPacket(MOQVideoTrack &vt, moq_media_sender_t *curSender,
							 struct encoder_packet *packet)
{
	obs_encoder_t *venc = obs_output_get_video_encoder2(output_, vt.encoderIdx);
	const char *codec = venc ? obs_encoder_get_codec(venc) : nullptr;

	std::vector<uint8_t> init = buildInitData(codec, packet->data, packet->size);
	if (init.empty()) {
		return nullptr;
	}

	vt.initData = std::move(init);
	vt.codec = buildCodecString(codec, vt.initData);
	vt.trackCodec = resolveTrackCodec(codec);

	moq_media_track_t *newTrack = createVideoTrack(vt, curSender);
	if (!newTrack) {
		blog(LOG_WARNING, "[obs-moq] failed to create track '%s' from first frame", vt.name.c_str());
		vt.packager.reset();
		return nullptr;
	}

	blog(LOG_INFO, "[obs-moq] track '%s' created from first frame (codec %s, init_data %zu bytes)", vt.name.c_str(),
	     vt.codec.c_str(), vt.initData.size());
	return newTrack;
}

moq_media_track_t *MOQOutput::createAudioTrack(moq_media_sender_t *newSender)
{
	moq_media_track_cfg_t tcfg = {};
	moq_media_track_cfg_init(&tcfg);
	tcfg.name = moq_bytes_cstr("audio");
	tcfg.media_type = MOQ_MEDIA_TYPE_AUDIO;
	tcfg.packaging = isCMAFEnabled_ ? MOQ_MEDIA_PACKAGING_CMAF : MOQ_MEDIA_PACKAGING_RAW;
	tcfg.codec = {reinterpret_cast<const uint8_t *>(audioCodec_.c_str()), audioCodec_.size()};
	tcfg.samplerate = audioConf_.samplerate;
	tcfg.channel_config = {reinterpret_cast<const uint8_t *>(audioConf_.channels.c_str()),
			       audioConf_.channels.size()};
	tcfg.bitrate = audioConf_.bitrate;
	tcfg.has_publisher_priority = true;
	tcfg.publisher_priority = kAudioPublisherPriority;

	if (isCMAFEnabled_) {
		if (!initCMAFAudioPackager()) {
			return nullptr;
		}

		tcfg.init_data = moq_cmaf_packager_init_segment(audioPackager_.get());
		tcfg.timescale = moq_cmaf_packager_timescale(audioPackager_.get());
	} else {
		tcfg.init_data = {locAudioInitData_.data(), locAudioInitData_.size()};
	}

	moq_media_track_t *newTrack = nullptr;
	moq_result_t result = moq_media_sender_add_track(newSender, &tcfg, &newTrack);
	if (result != MOQ_OK) {
		return nullptr;
	}
	return newTrack;
}

void MOQOutput::onReady(void *ctx, moq_media_sender_t *sender)
{
	MOQOutput *self = static_cast<MOQOutput *>(ctx);

	if (self->isStopping_.load()) {
		blog(LOG_INFO, "[obs-moq] session ready ignored: stop in progress");
		return;
	}

	self->connectTimeMs_.store(static_cast<int>((os_gettime_ns() - self->startTimeNs_) / 1000000.0));
	obs_encoder_group_t *group = self->createEncoderGroup();
	if (!obs_output_begin_data_capture(self->output_, 0)) {
		obs_encoder_group_destroy(group);
		blog(LOG_ERROR, "[obs-moq] failed to begin data capture");
		return;
	}

	obs_encoder_group_destroy(group);
	self->isRunning_.store(true);
	self->isReady_.store(true);
}

void MOQOutput::onClosed(void *ctx, moq_media_sender_t *sender, bool isFatal, uint64_t fatalCode)
{
	MOQOutput *self = static_cast<MOQOutput *>(ctx);
	if (self->isRunning_.exchange(false)) {
		obs_output_signal_stop(self->output_, OBS_OUTPUT_DISCONNECTED);
	} else if (!self->isReady_.load() && !self->isStopping_.load()) {
		obs_output_set_last_error(self->output_, obs_module_text("Error.Connect"));
		obs_output_signal_stop(self->output_, OBS_OUTPUT_CONNECT_FAILED);
	}
}

void MOQOutput::onTrackClosed(void *ctx, moq_media_sender_t *sender, moq_media_track_t *track)
{
	MOQOutput *self = static_cast<MOQOutput *>(ctx);
	if (self->isRunning_.exchange(false)) {
		obs_output_signal_stop(self->output_, OBS_OUTPUT_DISCONNECTED);
	}
}

bool MOQOutput::connect()
{
	moq_endpoint_cfg_t ecfg = {};
	moq_endpoint_cfg_init_sized(&ecfg, sizeof(ecfg));
	ecfg.url.data = reinterpret_cast<const uint8_t *>(url_.c_str());
	ecfg.url.len = url_.size();
	ecfg.insecure_skip_verify = endpointConf_.skipTlsVerify;
	ecfg.handshake_timeout_us = kMOQHandshakeTimeoutUs;

	ecfg.versions.struct_size = sizeof(ecfg.versions);
	if (endpointConf_.draftVersion) {
		ecfg.versions.policy = MOQ_VERSION_POLICY_EXACT;
		ecfg.versions.versions = &endpointConf_.draftVersion;
		ecfg.versions.version_count = 1;
	} else {
		ecfg.versions.policy = MOQ_VERSION_POLICY_AUTO;
	}

	moq_media_sender_cfg_t scfg = {};
	moq_media_sender_cfg_init_live_sized(&scfg, sizeof(scfg));
	scfg.endpoint = &ecfg;
	scfg.namespace_ = namespaceVal_;
	scfg.publish_tracks = true;
	scfg.drop_without_demand = true;
	scfg.catalog_revision = msfRevision_;

	moq_media_sender_callbacks_init_sized(&scfg.callbacks, sizeof(scfg.callbacks));
	scfg.callbacks.ctx = this;
	scfg.callbacks.on_ready = &MOQOutput::onReady;
	scfg.callbacks.on_closed = &MOQOutput::onClosed;
	scfg.callbacks.on_track_closed = &MOQOutput::onTrackClosed;

	moq_media_sender_t *mediaSender = nullptr;
	moq_result_t createResult = moq_media_sender_create(&scfg, &mediaSender);
	if (createResult != MOQ_OK) {
		blog(LOG_WARNING, "[obs-moq] failed to create the media sender: %s", moq_strerror(createResult));
		const char *error = (createResult == MOQ_ERR_UNSUPPORTED && endpointConf_.draftVersion)
					    ? "Error.UnsupportedVersion"
					    : "Error.Connect";
		obs_output_set_last_error(output_, obs_module_text(error));
		obs_output_signal_stop(output_, OBS_OUTPUT_CONNECT_FAILED);
		return false;
	}

	for (MOQVideoTrack &vt : videoTracks_) {
		if (vt.initData.empty()) {
			continue; // created from the first keyframe instead
		}

		vt.track = createVideoTrack(vt, mediaSender);
		if (!vt.track) {
			blog(LOG_WARNING, "[obs-moq] failed to create video track '%s'", vt.name.c_str());
			moq_media_sender_destroy(mediaSender);
			obs_output_signal_stop(output_, OBS_OUTPUT_ERROR);
			return false;
		}
	}

	moq_media_track_t *newAudioTrack = createAudioTrack(mediaSender);
	if (!newAudioTrack) {
		blog(LOG_WARNING, "[obs-moq] failed to create audio track");
		moq_media_sender_destroy(mediaSender);
		obs_output_signal_stop(output_, OBS_OUTPUT_ERROR);
		return false;
	}

	{
		std::lock_guard<std::mutex> lock(senderMutex_);
		sender_ = mediaSender;
		audioTrack_ = newAudioTrack;
	}

	return true;
}

void MOQOutput::destroySender()
{
	moq_media_sender_t *doomed = nullptr;
	{
		std::lock_guard<std::mutex> slock(senderMutex_);
		doomed = sender_;
		sender_ = nullptr;
		audioTrack_ = nullptr;
		videoTracks_.clear();
	}
	if (doomed) {
		moq_media_sender_destroy(doomed);
	}
}

bool MOQOutput::start()
{
	std::lock_guard<std::mutex> lock(startStopMutex_);

	blog(LOG_INFO, "[obs-moq] start() requested");

	if (startStopThread_.joinable()) {
		startStopThread_.join();
	}
	isStopping_.store(true);
	destroySender();

	if (!resolveServiceConfig()) {
		blog(LOG_ERROR, "[obs-moq] failed to resolve service config");
		return false;
	}

	releaseExtraVideo();

	const std::vector<std::string> extraCanvasUuids = readExtraCanvasUuids(obs_output_get_service(output_));
	if (!extraCanvasUuids.empty() && !setupExtraVideo(extraCanvasUuids)) {
		blog(LOG_ERROR, "[obs-moq] cannot start requested extra video");
		releaseExtraVideo();
		return false;
	}

	if (!obs_output_can_begin_data_capture(output_, 0)) {
		blog(LOG_ERROR, "[obs-moq] cannot begin data capture");
		releaseExtraVideo();
		return false;
	}
	if (!obs_output_initialize_encoders(output_, 0)) {
		blog(LOG_ERROR, "[obs-moq] failed to initialize encoders");
		releaseExtraVideo();
		return false;
	}

	isRunning_.store(false);
	isReady_.store(false);
	isStopping_.store(false);
	totalBytesSent_.store(0);
	connectTimeMs_.store(0);
	startTimeNs_ = os_gettime_ns();
	audioGroupSent_ = 0;

	const int64_t wallUs = std::chrono::duration_cast<std::chrono::microseconds>(
				       std::chrono::system_clock::now().time_since_epoch())
				       .count();
	epochOffsetUs_ = wallUs - static_cast<int64_t>(startTimeNs_ / 1000);

	startStopThread_ = std::thread(&MOQOutput::startThread, this);

	return true;
}

void MOQOutput::stop(bool signal, int code)
{
	isStopping_.store(true);

	std::lock_guard<std::mutex> lock(startStopMutex_);
	if (startStopThread_.joinable()) {
		startStopThread_.join();
	}

	bool wasRunning = isRunning_.exchange(false);

	if (signal) {
		obs_output_signal_stop(output_, code);
	} else if (wasRunning) {
		obs_output_end_data_capture(output_);
	}

	destroySender();

	audioPackager_.reset();

	releaseExtraVideo();
}

namespace {
bool reframeAnnexB(const TrackCodec *videoCodec, struct encoder_packet *packet, struct encoder_packet *out)
{
	if (packet->type != OBS_ENCODER_VIDEO) {
		return false;
	}

	if (videoCodec == &kCodecH264) {
		obs_parse_avc_packet(out, packet);
	} else if (videoCodec == &kCodecH265) {
		obs_parse_hevc_packet(out, packet);
	} else {
		return false;
	}

	if (out->size == 0 && packet->size > 0) {
		obs_encoder_packet_release(out);
		return false;
	}

	return true;
}
} // namespace

void MOQOutput::writeMediaObject(moq_media_track_t *track, struct encoder_packet *packet, const uint8_t *data,
				 size_t size, bool isSync, bool startsGroup, bool endsGroup)
{
	moq_rcbuf_t *payload = nullptr;
	// moq_rcbuf_create will copy the data into a new rcbuf, and increment the refcount.
	// We will need to decref it after sending, or if we don't send it.
	if (moq_rcbuf_create(moq_alloc_default(), data, size, &payload) != MOQ_OK) {
		blog(LOG_WARNING, "[obs-moq] failed to allocate the payload buffer");
		return;
	}

	// pts/dts advance by timebase_num per frame, so they are already in 1/timebase_den units.
	const uint64_t ptsUs = util_mul_div64(static_cast<uint64_t>(packet->pts), 1000000ull,
					      static_cast<uint64_t>(packet->timebase_den));
	const uint64_t dtsUs = util_mul_div64(static_cast<uint64_t>(packet->dts), 1000000ull,
					      static_cast<uint64_t>(packet->timebase_den));

	moq_media_send_object_t obj = {};
	obj.struct_size = sizeof(obj);
	obj.payload = payload;
	obj.properties = nullptr;
	obj.is_sync = isSync;
	obj.starts_group = startsGroup;
	obj.ends_group = endsGroup;
	obj.presentation_time_us = ptsUs;
	obj.decode_time_us = dtsUs;

	const int64_t captureUs = static_cast<int64_t>(packet->sys_dts_usec) + epochOffsetUs_;
	if (epochOffsetUs_ > 0 && captureUs > 0 && static_cast<uint64_t>(captureUs) <= MOQ_QUIC_VARINT_MAX) {
		obj.has_capture_time = true;
		obj.capture_time_us = static_cast<uint64_t>(captureUs);
	}

	if (isCMAFEnabled_ && startsGroup) {
		obj.has_sap_type = true;
		obj.sap_type = MOQ_SAP_TYPE_1;
	}

	if (moq_media_sender_write(sender_, track, &obj) != MOQ_OK) {
		moq_rcbuf_decref(payload);
		return;
	}

	totalBytesSent_.fetch_add(size);
}

void MOQOutput::sendVideoPacket(MOQVideoTrack &vt, struct encoder_packet *packet)
{
	if (!sender_) {
		return;
	}

	if (!vt.track) {
		if (!packet->keyframe) {
			return;
		}
		// Expects annex-b, thus we don't use the reframed packet
		vt.track = createVideoTrackFromPacket(vt, sender_, packet);
		if (!vt.track) {
			return;
		}
	}

	moq_bytes_t fragment = {packet->data, packet->size};
	struct encoder_packet reframed = {};
	bool didReframe = false;
	if (isCMAFEnabled_) {
		if (!packagePacket(vt.packager.get(), vt.trackCodec, packet, vt.sampleDuration, cmafScratch_,
				   &fragment)) {
			blog(LOG_DEBUG, "[obs-moq] dropping a packet that could not be packaged");
			return;
		}
	} else if (reframeAnnexB(vt.trackCodec, packet, &reframed)) {
		didReframe = true;
		fragment = {reframed.data, reframed.size};
	}

	writeMediaObject(vt.track, packet, fragment.data, fragment.len, packet->keyframe, packet->keyframe, false);

	if (didReframe) {
		obs_encoder_packet_release(&reframed);
	}
}

void MOQOutput::sendAudioPacket(struct encoder_packet *packet, bool startsGroup, bool endsGroup)
{
	if (!sender_ || !audioTrack_) {
		return;
	}

	moq_bytes_t fragment = {packet->data, packet->size};
	if (isCMAFEnabled_ && !packagePacket(audioPackager_.get(), audioTrackCodec_, packet, audioConf_.frameSize,
					     cmafScratch_, &fragment)) {
		blog(LOG_DEBUG, "[obs-moq] dropping a packet that could not be packaged");
		return;
	}

	writeMediaObject(audioTrack_, packet, fragment.data, fragment.len, true, startsGroup, endsGroup);
}

void MOQOutput::data(struct encoder_packet *packet)
{
	if (!packet) {
		stop(true, OBS_OUTPUT_ENCODE_ERROR);
		return;
	}

	if (!isRunning_.load()) {
		return;
	}

	std::lock_guard<std::mutex> lock(senderMutex_);

	if (packet->type == OBS_ENCODER_VIDEO) {
		for (MOQVideoTrack &vt : videoTracks_) {
			if (vt.encoderIdx == packet->track_idx) {
				sendVideoPacket(vt, packet);
				break;
			}
		}
	} else if (packet->type == OBS_ENCODER_AUDIO) {
		const bool startsGroup = audioGroupSent_ == 0;
		const bool endsGroup = ++audioGroupSent_ == audioGroupFrames_;
		if (endsGroup) {
			audioGroupSent_ = 0;
		}
		sendAudioPacket(packet, startsGroup, endsGroup);
	}
}

void MOQOutput::startThread()
{
	blog(LOG_INFO, "[obs-moq] starting");

	if (!loadVideoTracks()) {
		blog(LOG_ERROR, "[obs-moq] failed to configure video tracks");
		return;
	}

	if (!loadAudioEncoderSettings()) {
		blog(LOG_ERROR, "[obs-moq] failed to configure audio track");
		return;
	}

	if (!connect()) {
		blog(LOG_ERROR, "[obs-moq] failed to connect");
		return;
	}
}

void registerMOQOutput()
{
	struct obs_output_info info = {};
	info.id = "moq_output";
	uint32_t flags = OBS_OUTPUT_AV | OBS_OUTPUT_ENCODED | OBS_OUTPUT_SERVICE | OBS_OUTPUT_MULTI_TRACK_VIDEO;
#ifdef OBS_OUTPUT_NO_INTERLEAVE
	flags |= OBS_OUTPUT_NO_INTERLEAVE;
#else
	blog(LOG_INFO, "[obs-moq] libobs does not have OBS_OUTPUT_NO_INTERLEAVE; the interleaver will remain active");
#endif
	info.flags = flags;
	info.protocols = "MOQ";
	info.encoded_video_codecs = "h264;hevc;av1";
	info.encoded_audio_codecs = "aac;opus";

	info.get_name = [](void *) -> const char * {
		return obs_module_text("Output.Name");
	};
	info.create = [](obs_data_t *settings, obs_output_t *output) -> void * {
		return new MOQOutput(settings, output);
	};
	info.destroy = [](void *privData) {
		delete static_cast<MOQOutput *>(privData);
	};
	info.start = [](void *privData) -> bool {
		return static_cast<MOQOutput *>(privData)->start();
	};
	info.stop = [](void *privData, uint64_t) {
		static_cast<MOQOutput *>(privData)->stop(true);
	};
	info.encoded_packet = [](void *privData, struct encoder_packet *packet) {
		static_cast<MOQOutput *>(privData)->data(packet);
	};
	info.get_total_bytes = [](void *privData) -> uint64_t {
		return static_cast<MOQOutput *>(privData)->getTotalBytes();
	};
	info.get_connect_time_ms = [](void *privData) -> int {
		return static_cast<MOQOutput *>(privData)->getConnectTimeMs();
	};

	obs_register_output(&info);
	blog(LOG_INFO, "[obs-moq] registered output '%s' (protocol MOQ)", info.id);
}