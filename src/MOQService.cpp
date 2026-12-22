#include "MOQService.hpp"

#include "extra-canvas.hpp"

#include <obs.hpp>

#include <moq/session.h>

#include <algorithm>
#include <string_view>
#include <vector>

const char *audioCodecs[] = {"aac", "opus", nullptr};
const char *videoCodecs[] = {"h264", "hevc", "av1", nullptr};

MOQService::MOQService(obs_data_t *settings, obs_service_t *service)
{
	update(settings);
}

void MOQService::update(obs_data_t *settings)
{
	server = obs_data_get_string(settings, "server");
	// todo: verify that this is the correct key for the namespace
	moqNamespace = obs_data_get_string(settings, "key");
	blog(LOG_DEBUG, "[obs-moq] service updated: server='%s' namespace='%s'", server.c_str(), moqNamespace.c_str());
}

void MOQService::defaults(obs_data_t *settings)
{
	obs_data_set_default_bool(settings, kSettingSkipTlsVerify, false);
	obs_data_set_default_int(settings, kSettingDraftVersion, 0);
	obs_data_set_default_string(settings, kSettingContainer, kContainerLOC);
	obs_data_set_default_string(settings, kSettingMsfRevision, kMsfRevisionLatest);
}

std::vector<moq_msf_revision_t> supportedMsfRevisions()
{
	size_t count{0};
	moq_msf_revisions_supported(nullptr, 0, &count);
	std::vector<moq_msf_revision_t> revisions(count);
	moq_msf_revisions_supported(revisions.data(), revisions.size(), &count);
	return revisions;
}

std::vector<std::string> unavailableExtraCanvases(obs_data_t *settings)
{
	std::vector<std::string> registered;
	for (const ExtraCanvasEntry &entry : extraCanvasList()) {
		registered.push_back(entry.uuid);
	}

	std::vector<std::string> uuids;
	const std::string_view prefix{kSettingExtraCanvasPrefix};
	for (obs_data_item_t *item = obs_data_first(settings); item; obs_data_item_next(&item)) {
		const std::string_view name{obs_data_item_get_name(item)};
		if (name.substr(0, prefix.size()) != prefix || !obs_data_item_get_bool(item)) {
			continue;
		}
		const std::string_view uuid{name.substr(prefix.size())};
		if (std::find(registered.begin(), registered.end(), uuid) == registered.end()) {
			uuids.emplace_back(uuid);
		}
	}
	return uuids;
}

namespace {
bool addUnavailableExtraCanvases(obs_properties_t *props, obs_property_t *, obs_data_t *settings)
{
	bool added = false;
	for (const std::string &uuid : unavailableExtraCanvases(settings)) {
		const std::string key = extraCanvasSettingKey(uuid);
		if (obs_properties_get(props, key.c_str())) {
			continue;
		}
		obs_properties_add_bool(props, key.c_str(), obs_module_text("Service.ExtraCanvas.Unavailable"));
		added = true;
	}
	return added;
}
} // namespace

obs_properties_t *MOQService::properties()
{
	obs_properties_t *ppts = obs_properties_create();

	obs_properties_add_text(ppts, "server", obs_module_text("Service.Server"), OBS_TEXT_DEFAULT);
	obs_properties_add_text(ppts, "key", obs_module_text("Service.Namespace"), OBS_TEXT_DEFAULT);

	obs_property_t *skipTls =
		obs_properties_add_bool(ppts, kSettingSkipTlsVerify, obs_module_text("Service.SkipTlsVerify"));
	obs_property_set_long_description(skipTls, obs_module_text("Service.SkipTlsVerify.Desc"));

	obs_property_t *draft = obs_properties_add_list(ppts, kSettingDraftVersion,
							obs_module_text("Service.DraftVersion"), OBS_COMBO_TYPE_LIST,
							OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(draft, obs_module_text("Service.DraftVersion.Auto"), 0);

	size_t versionCount{0};
	moq_versions_supported(nullptr, 0, &versionCount);
	std::vector<moq_version_t> versions(versionCount);
	moq_versions_supported(versions.data(), versions.size(), &versionCount);
	for (moq_version_t version : versions) {
		obs_property_list_add_int(draft, std::to_string(version).c_str(), version);
	}
	obs_property_set_long_description(draft, obs_module_text("Service.DraftVersion.Desc"));

	obs_property_t *container = obs_properties_add_list(ppts, kSettingContainer,
							    obs_module_text("Service.Container"), OBS_COMBO_TYPE_LIST,
							    OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(container, "LOC", kContainerLOC);
	obs_property_list_add_string(container, "CMAF", kContainerCMAF);
	obs_property_set_long_description(container, obs_module_text("Service.Container.Desc"));

	obs_property_t *msfRevision = obs_properties_add_list(ppts, kSettingMsfRevision,
							      obs_module_text("Service.MsfRevision"),
							      OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(msfRevision, obs_module_text("Service.MsfRevision.Latest"), kMsfRevisionLatest);
	for (moq_msf_revision_t revision : supportedMsfRevisions()) {
		const char *name = moq_msf_revision_name(revision);
		obs_property_list_add_string(msfRevision, name, name);
	}
	obs_property_set_long_description(msfRevision, obs_module_text("Service.MsfRevision.Desc"));

	const std::vector<ExtraCanvasEntry> canvases = extraCanvasList();
	obs_property_t *extra = obs_properties_add_text(ppts, kSettingExtraCanvases,
							obs_module_text("Service.ExtraCanvas"), OBS_TEXT_INFO);
	obs_property_set_long_description(extra, obs_module_text(canvases.empty() ? "Service.ExtraCanvas.None"
										  : "Service.ExtraCanvas.Desc"));
	obs_property_set_modified_callback(extra, addUnavailableExtraCanvases);
	for (const ExtraCanvasEntry &entry : canvases) {
		obs_properties_add_bool(ppts, extraCanvasSettingKey(entry.uuid).c_str(), entry.name.c_str());
	}

	return ppts;
}

namespace {
void disableBframes(obs_data_t *videoSettings)
{
	obs_data_set_int(videoSettings, "bf", 0);
	obs_data_set_bool(videoSettings, "bframes", false);
}
} // namespace

// todo: validate if we need custom encoder settings
void MOQService::applyEncoderSettings(obs_data_t *videoSettings, obs_data_t *audioSettings)
{
	if (videoSettings) {
		disableBframes(videoSettings);
		//todo: check if this is needed
		obs_data_set_bool(videoSettings, "repeat_headers", true);
		obs_data_set_int(videoSettings, "keyint_sec", 2);
	}
}

bool MOQService::initialize(obs_output_t *output)
{
	obs_encoder_t *venc = obs_output_get_video_encoder(output);
	if (!venc) {
		return true;
	}

	const char *encId = obs_encoder_get_id(venc);
	if (!encId) {
		return true;
	}

	OBSDataAutoRelease overrides = obs_data_create();
	disableBframes(overrides);

	const std::string_view encoderId{encId};
	if (encoderId == "obs_x264") {
		obs_data_set_string(overrides, "tune", "zerolatency");
	}

	constexpr std::string_view kVTEncoderIdPrefix{"com.apple.videotoolbox.videoencoder."};
	if (encoderId.substr(0, kVTEncoderIdPrefix.size()) == kVTEncoderIdPrefix) {
		obs_data_set_bool(overrides, "low_latency", true);
	}

	obs_encoder_update(venc, overrides);

	return true;
}

const char *MOQService::getConnectInfo(enum obs_service_connect_info info)
{
	switch (info) {
	case OBS_SERVICE_CONNECT_INFO_SERVER_URL:
		return server.c_str();
	case OBS_SERVICE_CONNECT_INFO_STREAM_KEY:
		return moqNamespace.c_str();
	default:
		return nullptr;
	}
}

bool MOQService::canTryToConnect()
{
	return !server.empty();
}

void registerMOQService()
{
	struct obs_service_info info = {};

	info.id = "MOQ";
	info.get_name = [](void *) -> const char * {
		return obs_module_text("Service.Name");
	};
	info.create = [](obs_data_t *settings, obs_service_t *service) -> void * {
		return new MOQService(settings, service);
	};
	info.destroy = [](void *priv) {
		delete static_cast<MOQService *>(priv);
	};
	info.update = [](void *priv, obs_data_t *settings) {
		static_cast<MOQService *>(priv)->update(settings);
	};
	info.get_defaults = [](obs_data_t *settings) {
		MOQService::defaults(settings);
	};
	info.get_properties = [](void *) -> obs_properties_t * {
		return MOQService::properties();
	};
	info.get_protocol = [](void *) -> const char * {
		return "MOQ";
	};
	info.get_url = [](void *priv) -> const char * {
		return static_cast<MOQService *>(priv)->server.c_str();
	};
	info.get_output_type = [](void *) -> const char * {
		return "moq_output";
	};
	info.apply_encoder_settings = [](void *, obs_data_t *videoSettings, obs_data_t *audioSettings) {
		MOQService::applyEncoderSettings(videoSettings, audioSettings);
	};
	info.initialize = [](void *, obs_output_t *output) -> bool {
		return MOQService::initialize(output);
	};

	info.get_supported_video_codecs = [](void *) -> const char ** {
		return videoCodecs;
	};
	info.get_supported_audio_codecs = [](void *) -> const char ** {
		return audioCodecs;
	};
	info.can_try_to_connect = [](void *privData) -> bool {
		return static_cast<MOQService *>(privData)->canTryToConnect();
	};
	info.get_connect_info = [](void *privData, uint32_t type) -> const char * {
		return static_cast<MOQService *>(privData)->getConnectInfo(static_cast<obs_service_connect_info>(type));
	};

	obs_register_service(&info);
	blog(LOG_INFO, "[obs-moq] registered service '%s' (protocol MOQ -> output moq_output)", info.id);
}