#include "extra-canvas.hpp"

namespace {
bool collectSelectableCanvas(void *param, obs_canvas_t *canvas)
{
	auto *entries = static_cast<std::vector<ExtraCanvasEntry> *>(param);

	const uint32_t flags = obs_canvas_get_flags(canvas);
	if (flags & MAIN) {
		return true; // skip the main canvas (it's not "extra")
	}
	if (flags & EPHEMERAL) {
		return true; // skip previews
	}
	if (!obs_canvas_has_video(canvas)) {
		return true;
	}

	const char *name = obs_canvas_get_name(canvas);
	const char *uuid = obs_canvas_get_uuid(canvas);
	if (name && uuid) {
		entries->push_back({name, uuid});
	}

	return true;
}
} // namespace

std::vector<ExtraCanvasEntry> extraCanvasList()
{
	std::vector<ExtraCanvasEntry> entries;
	obs_enum_canvases(collectSelectableCanvas, &entries);
	return entries;
}

bool extraCanvasResolve(const char *uuid, ExtraCanvasInfo *info)
{
	if (!info || !uuid || !*uuid) {
		return false;
	}

	*info = {};

	obs_canvas_t *canvas = obs_get_canvas_by_uuid(uuid);
	if (!canvas) {
		blog(LOG_WARNING, "[obs-moq] extra canvas %s is not registered", uuid);
		return false;
	}

	const char *name = obs_canvas_get_name(canvas);
	info->name = name ? name : "";

	video_t *video = obs_canvas_get_video(canvas);
	struct obs_video_info ovi = {};
	obs_canvas_get_video_info(canvas, &ovi);
	obs_canvas_release(canvas);

	if (!video) {
		blog(LOG_WARNING, "[obs-moq] extra canvas %s has no video mix", uuid);
		return false;
	}

	info->video = video;
	info->width = video_output_get_width(video);
	info->height = video_output_get_height(video);
	info->fpsNum = ovi.fps_num;
	info->fpsDen = ovi.fps_den;

	return info->width && info->height && info->fpsNum && info->fpsDen;
}
