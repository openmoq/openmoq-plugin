#pragma once
#include <obs-module.h>

#include <moq/msf.h>

#include <string>
#include <vector>

inline constexpr const char *kSettingServer = "server";
inline constexpr const char *kSettingKey = "key";
inline constexpr const char *kSettingSkipTlsVerify = "skip_tls_verify";
inline constexpr const char *kSettingDraftVersion = "draft_version";
inline constexpr const char *kSettingContainer = "container";
inline constexpr const char *kSettingMsfRevision = "msf_revision";
inline constexpr const char *kSettingExtraCanvases = "extra_canvases";
inline constexpr const char *kSettingExtraCanvasPrefix = "extra_canvas_";

inline constexpr const char *kContainerLOC = "loc";
inline constexpr const char *kContainerCMAF = "cmaf";

inline constexpr const char *kMsfRevisionLatest = "latest";

inline std::string extraCanvasSettingKey(const std::string &uuid)
{
	return kSettingExtraCanvasPrefix + uuid;
}

std::vector<std::string> unavailableExtraCanvases(obs_data_t *settings);

std::vector<moq_msf_revision_t> supportedMsfRevisions();

class MOQService {
public:
	std::string server;
	std::string moqNamespace;

	MOQService(obs_data_t *settings, obs_service_t *service);

	void update(obs_data_t *settings);
	static void defaults(obs_data_t *settings);
	static void applyEncoderSettings(obs_data_t *videoSettings, obs_data_t *audioSettings);
	static bool initialize(obs_output_t *output);
	static obs_properties_t *properties();
	const char *getConnectInfo(enum obs_service_connect_info info);
	bool canTryToConnect();
};

void registerMOQService();