#include "MOQService.hpp"

#include "extra-canvas.hpp"

#include <obs.hpp>

#include <moq/session.h>

#include <algorithm>
#include <string_view>
#include <vector>

const char *audio_codecs[] = {"aac", "opus", nullptr};
const char *video_codecs[] = {"h264", "hevc", "av1", nullptr};

MOQService::MOQService(obs_data_t *settings, obs_service_t *service)
{
	Update(settings);
}

void MOQService::Update(obs_data_t *settings)
{
	server = obs_data_get_string(settings, "server");
	// todo: verify that this is the correct key for the namespace
	moq_namespace = obs_data_get_string(settings, "key");
	blog(LOG_DEBUG, "[obs-moq] service updated: server='%s' namespace='%s'", server.c_str(), moq_namespace.c_str());
}

void MOQService::Defaults(obs_data_t *settings)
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

std::vector<std::string> UnavailableExtraCanvases(obs_data_t *settings)
{
	std::vector<std::string> registered;
	for (const extra_canvas_entry &entry : extra_canvas_list()) {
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
bool add_unavailable_extra_canvases(obs_properties_t *props, obs_property_t *, obs_data_t *settings)
{
	bool added = false;
	for (const std::string &uuid : UnavailableExtraCanvases(settings)) {
		const std::string key = ExtraCanvasSettingKey(uuid);
		if (obs_properties_get(props, key.c_str())) {
			continue;
		}
		obs_properties_add_bool(props, key.c_str(), obs_module_text("Service.ExtraCanvas.Unavailable"));
		added = true;
	}
	return added;
}
} // namespace

obs_properties_t *MOQService::Properties()
{
	obs_properties_t *ppts = obs_properties_create();

	obs_properties_add_text(ppts, "server", obs_module_text("Service.Server"), OBS_TEXT_DEFAULT);
	obs_properties_add_text(ppts, "key", obs_module_text("Service.Namespace"), OBS_TEXT_DEFAULT);

	obs_property_t *skip_tls =
		obs_properties_add_bool(ppts, kSettingSkipTlsVerify, obs_module_text("Service.SkipTlsVerify"));
	obs_property_set_long_description(skip_tls, obs_module_text("Service.SkipTlsVerify.Desc"));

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

	const std::vector<extra_canvas_entry> canvases = extra_canvas_list();
	obs_property_t *extra = obs_properties_add_text(ppts, kSettingExtraCanvases,
							obs_module_text("Service.ExtraCanvas"), OBS_TEXT_INFO);
	obs_property_set_long_description(extra, obs_module_text(canvases.empty() ? "Service.ExtraCanvas.None"
										  : "Service.ExtraCanvas.Desc"));
	obs_property_set_modified_callback(extra, add_unavailable_extra_canvases);
	for (const extra_canvas_entry &entry : canvases) {
		obs_properties_add_bool(ppts, ExtraCanvasSettingKey(entry.uuid).c_str(), entry.name.c_str());
	}

	return ppts;
}

namespace {
void disable_bframes(obs_data_t *video_settings)
{
	obs_data_set_int(video_settings, "bf", 0);
	obs_data_set_bool(video_settings, "bframes", false);
}
} // namespace

// todo: validate if we need custom encoder settings
void MOQService::ApplyEncoderSettings(obs_data_t *video_settings, obs_data_t *audio_settings)
{
	if (video_settings) {
		disable_bframes(video_settings);
		//todo: check if this is needed
		obs_data_set_bool(video_settings, "repeat_headers", true);
		obs_data_set_int(video_settings, "keyint_sec", 2);
	}
}

bool MOQService::Initialize(obs_output_t *output)
{
	obs_encoder_t *venc = obs_output_get_video_encoder(output);
	if (!venc) {
		return true;
	}

	const char *enc_id = obs_encoder_get_id(venc);
	if (!enc_id) {
		return true;
	}

	OBSDataAutoRelease overrides = obs_data_create();
	disable_bframes(overrides);

	const std::string_view encoder_id{enc_id};
	if (encoder_id == "obs_x264") {
		obs_data_set_string(overrides, "tune", "zerolatency");
	}

	constexpr std::string_view kVTEncoderIdPrefix{"com.apple.videotoolbox.videoencoder."};
	if (encoder_id.substr(0, kVTEncoderIdPrefix.size()) == kVTEncoderIdPrefix) {
		obs_data_set_bool(overrides, "low_latency", true);
	}

	obs_encoder_update(venc, overrides);

	return true;
}

const char *MOQService::GetConnectInfo(enum obs_service_connect_info info)
{
	switch (info) {
	case OBS_SERVICE_CONNECT_INFO_SERVER_URL:
		return server.c_str();
	case OBS_SERVICE_CONNECT_INFO_STREAM_KEY:
		return moq_namespace.c_str();
	default:
		return nullptr;
	}
}

bool MOQService::CanTryToConnect()
{
	return !server.empty();
}

void register_moq_service()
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
		static_cast<MOQService *>(priv)->Update(settings);
	};
	info.get_defaults = [](obs_data_t *settings) {
		MOQService::Defaults(settings);
	};
	info.get_properties = [](void *) -> obs_properties_t * {
		return MOQService::Properties();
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
	info.apply_encoder_settings = [](void *, obs_data_t *video_settings, obs_data_t *audio_settings) {
		MOQService::ApplyEncoderSettings(video_settings, audio_settings);
	};
	info.initialize = [](void *, obs_output_t *output) -> bool {
		return MOQService::Initialize(output);
	};

	info.get_supported_video_codecs = [](void *) -> const char ** {
		return video_codecs;
	};
	info.get_supported_audio_codecs = [](void *) -> const char ** {
		return audio_codecs;
	};
	info.can_try_to_connect = [](void *priv_data) -> bool {
		return static_cast<MOQService *>(priv_data)->CanTryToConnect();
	};
	info.get_connect_info = [](void *priv_data, uint32_t type) -> const char * {
		return static_cast<MOQService *>(priv_data)->GetConnectInfo(
			static_cast<obs_service_connect_info>(type));
	};

	obs_register_service(&info);
	blog(LOG_INFO, "[obs-moq] registered service '%s' (protocol MOQ -> output moq_output)", info.id);
}