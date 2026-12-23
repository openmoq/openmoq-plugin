#pragma once
#include <obs-module.h>

#include <moq/cmaf_packager.h>
#include <moq/media_object.h>
#include <moq/media_sender.h>
#include <moq/msf.h>
#include <moq/url.h>
#include <moq/wire.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct CMAFPackagerDeleter {
	void operator()(moq_cmaf_packager_t *p) const { moq_cmaf_packager_destroy(p); }
};

using CMAFPackagerPtr = std::unique_ptr<moq_cmaf_packager_t, CMAFPackagerDeleter>;

struct TrackCodec;

struct VideoConfig {
	uint32_t videoWidth = 0;
	uint32_t videoHeight = 0;
	uint32_t fpsNum = 0;
	uint32_t fpsDen = 0;
	uint32_t keyintSec = 0;
	uint64_t bitrate = 0;
};

struct AudioConfig {
	uint32_t samplerate = 0;
	uint32_t channelCount = 0;
	uint32_t frameSize = 0;
	std::string channels;
	uint64_t bitrate = 0;
};

struct EndpointConfig {
	bool skipTlsVerify = false;
	moq_version_t draftVersion = static_cast<moq_version_t>(0); // 0 : negotiate automatically
};

struct MOQVideoTrack {
	size_t encoderIdx = 0;
	std::string name;

	bool hasAltGroup = false;
	int altGroup = 0;

	VideoConfig conf = {};
	std::vector<uint8_t> initData;
	std::string codec;
	const TrackCodec *trackCodec = nullptr;

	std::string label;

	CMAFPackagerPtr packager;
	uint32_t sampleDuration = 0;

	moq_media_track_t *track = nullptr;
};

class MOQOutput {
public:
	MOQOutput(obs_data_t *settings, obs_output_t *output);
	~MOQOutput();

	bool start();
	void stop(bool signal = true, int code = OBS_OUTPUT_SUCCESS);
	void data(struct encoder_packet *packet);

	size_t getTotalBytes() { return totalBytesSent_; }

	int getConnectTimeMs() { return connectTimeMs_; }

private:
	void startThread();
	bool splitNamespace(std::string &error);
	bool loadVideoTracks();
	bool addVideoTrack(size_t encoderIdx, bool multitrack, const std::string &label);
	bool loadVideoEncoderSettings(MOQVideoTrack &vt);
	bool loadAudioEncoderSettings();
	bool initCMAFVideoPackager(MOQVideoTrack &vt);
	bool initCMAFAudioPackager();
	moq_media_track_t *createVideoTrack(MOQVideoTrack &vt, moq_media_sender_t *newSender);
	moq_media_track_t *createVideoTrackFromPacket(MOQVideoTrack &vt, moq_media_sender_t *curSender,
						      struct encoder_packet *packet);
	moq_media_track_t *createAudioTrack(moq_media_sender_t *newSender);
	void writeMediaObject(moq_media_track_t *track, struct encoder_packet *packet, const uint8_t *data, size_t size,
			      bool isSync, bool startsGroup, bool endsGroup);
	void sendVideoPacket(MOQVideoTrack &vt, struct encoder_packet *packet);
	void sendAudioPacket(struct encoder_packet *packet, bool startsGroup, bool endsGroup);
	bool resolveServiceConfig();
	bool setupExtraVideo(const std::vector<std::string> &canvasUuids);
	void releaseExtraVideo();
	obs_encoder_group_t *createEncoderGroup();
	bool loadEndpointSettings(obs_service_t *service);
	void loadContainerSettings(obs_service_t *service);
	void resolveAudioGroupFrames(obs_encoder_t *aenc);
	bool connect();
	void destroySender();

	static void onReady(void *ctx, moq_media_sender_t *sender);
	static void onClosed(void *ctx, moq_media_sender_t *sender, bool isFatal, uint64_t fatalCode);
	static void onTrackClosed(void *ctx, moq_media_sender_t *sender, moq_media_track_t *track);

	obs_output_t *output_ = nullptr;

	std::mutex startStopMutex_;
	std::mutex senderMutex_;
	std::thread startStopThread_;

	std::atomic<size_t> totalBytesSent_{0};
	std::atomic<int> connectTimeMs_{0};
	int64_t startTimeNs_ = 0;

	int64_t epochOffsetUs_ = 0;

	std::atomic<bool> isStopping_{false};
	std::atomic<bool> isRunning_{false};
	std::atomic<bool> isReady_{false};

	std::vector<obs_encoder_t *> extraEncoders_;
	std::vector<std::string> extraCanvasNames_;

	AudioConfig audioConf_;
	EndpointConfig endpointConf_;

	std::vector<uint8_t> audioInitData_;
	std::vector<uint8_t> locAudioInitData_;
	std::string audioCodec_;
	const TrackCodec *audioTrackCodec_ = nullptr;

	std::string url_;
	moq_namespace_t namespaceVal_ = {};

	std::string streamKey_;
	std::vector<moq_bytes_t> nsBytes_;

	moq_media_sender_t *sender_ = nullptr;
	std::vector<MOQVideoTrack> videoTracks_;
	moq_media_track_t *audioTrack_ = nullptr;

	bool isCMAFEnabled_ = false;
	moq_msf_revision_t msfRevision_{};

	uint32_t audioGroupFrames_ = 0;
	uint32_t audioGroupSent_ = 0;

	CMAFPackagerPtr audioPackager_;
	std::vector<uint8_t> cmafScratch_;
};

void registerMOQOutput();