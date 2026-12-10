#include "encoder_policy.h"

#include <cstring>

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/config-file.h>
#include <util/dstr.h>

#define LOG(level, fmt, ...) blog(level, "[gamecap] " fmt, ##__VA_ARGS__)

namespace gamecap {

namespace {

// The hardware encoder of Apple silicon and recent Intel Macs.
const char *kAppleHevc = "com.apple.videotoolbox.videoencoder.ave.hevc";

bool encoder_exists(const char *id)
{
	return obs_get_encoder_codec(id) != nullptr;
}

bool is_hevc(const char *encoder_id)
{
	const char *codec = encoder_id ? obs_get_encoder_codec(encoder_id) : nullptr;
	return codec && strcmp(codec, "hevc") == 0;
}

} // namespace

bool apply_codec_policy(const Config &cfg)
{
	if (cfg.video_codec != "hevc")
		return false;
	config_t *profile = obs_frontend_get_profile_config();
	if (!profile)
		return false;

	const char *mode = config_get_string(profile, "Output", "Mode");
	const bool adv = mode && astrcmpi(mode, "Advanced") == 0;

	if (!adv) {
		// Simple output mode names encoders by family, not by id.
		const char *quality = config_get_string(profile, "SimpleOutput", "RecQuality");
		if (quality && (strcmp(quality, "Stream") == 0 || strcmp(quality, "Lossless") == 0)) {
			LOG(LOG_WARNING,
			    "recording quality is set to '%s', which does not use a separate recording encoder; "
			    "the codec was left unchanged",
			    quality);
			return false;
		}
		const char *current = config_get_string(profile, "SimpleOutput", "RecEncoder");
		if (current && strstr(current, "hevc"))
			return false;

		const char *pick = nullptr;
		if (encoder_exists("obs_nvenc_hevc_tex") || encoder_exists("ffmpeg_hevc_nvenc"))
			pick = "nvenc_hevc";
		else if (encoder_exists("h265_texture_amf"))
			pick = "amd_hevc";
		else if (encoder_exists(kAppleHevc))
			pick = "apple_hevc";
		if (!pick) {
			LOG(LOG_WARNING, "no hardware HEVC encoder on this machine; recording stays on '%s'",
			    current ? current : "?");
			return false;
		}
		config_set_string(profile, "SimpleOutput", "RecEncoder", pick);
		config_save_safe(profile, "tmp", nullptr);
		LOG(LOG_INFO, "recording encoder changed from '%s' to '%s' (HEVC)", current ? current : "?", pick);
		return true;
	}

	const char *current = config_get_string(profile, "AdvOut", "RecEncoder");
	if (is_hevc(current))
		return false;
	const char *pick = nullptr;
	for (const char *id :
	     {"obs_nvenc_hevc_tex", "ffmpeg_hevc_nvenc", "h265_texture_amf", "obs_qsv11_hevc", kAppleHevc}) {
		if (encoder_exists(id)) {
			pick = id;
			break;
		}
	}
	if (!pick) {
		LOG(LOG_WARNING, "no hardware HEVC encoder on this machine; recording stays on '%s'",
		    current ? current : "?");
		return false;
	}
	config_set_string(profile, "AdvOut", "RecEncoder", pick);
	config_save_safe(profile, "tmp", nullptr);
	LOG(LOG_INFO, "recording encoder changed from '%s' to '%s' (HEVC)", current ? current : "?", pick);
	return true;
}

} // namespace gamecap
