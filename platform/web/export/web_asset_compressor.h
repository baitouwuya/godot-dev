/**************************************************************************/
/*  web_asset_compressor.h                                                */
/**************************************************************************/

#pragma once

#include "core/io/compression.h"
#include "core/string/ustring.h"
#include "core/templates/hash_set.h"
#include "core/templates/vector.h"

class Image;

class WebAssetCompressor {
public:
	enum Preset {
		PRESET_DISABLED,
		PRESET_LOSSLESS,
		PRESET_NEAR_LOSSLESS,
		PRESET_CUSTOM,
	};

	enum ImageMode {
		IMAGE_KEEP,
		IMAGE_WEBP_LOSSLESS,
		IMAGE_WEBP_LOSSY,
		IMAGE_BASIS_UASTC,
		IMAGE_BASIS_ETC1S,
		IMAGE_AUTO_WEBP_BASIS,
	};

	enum MeshOptimizeMode {
		MESH_OPT_DISABLED,
		MESH_OPT_LOSSLESS,
		MESH_OPT_NEAR_LOSSLESS,
	};

	enum VideoMode {
		VIDEO_DISABLED,
		VIDEO_THEORA_FFMPEG,
	};

	enum WavMode {
		WAV_KEEP,
		WAV_LOSSLESS_ZSTD,
		WAV_QOA,
		WAV_IMA_ADPCM,
	};

	struct Config {
		Preset preset = PRESET_DISABLED;
		bool cache_enabled = true;

		ImageMode image_mode = IMAGE_KEEP;
		float image_quality = 0.88f;
		int image_max_size = 0;
		bool preserve_progressive_mips = true;
		bool skip_normal_maps = true;

		bool compress_binary_resources = false;
		MeshOptimizeMode optimize_meshes = MESH_OPT_DISABLED;
		float mesh_simplify_ratio = 0.0f;

		VideoMode video_mode = VIDEO_DISABLED;
		int video_quality = 7;
		int video_max_height = 1080;
		String ffmpeg_path;

		WavMode wav_mode = WAV_KEEP;
		int wav_min_size_kb = 16;
		bool precompress_gzip = false;

		static Config for_preset(Preset p_preset);
	};

	struct Stats {
		uint64_t transformed = 0;
		uint64_t cached = 0;
		uint64_t skipped = 0;
		uint64_t original_bytes = 0;
		uint64_t compressed_bytes = 0;
	};

	struct CategoryStats {
		uint64_t transformed = 0;
		uint64_t cached = 0;
		uint64_t skipped = 0;
		uint64_t original_bytes = 0;
		uint64_t compressed_bytes = 0;
	};

private:
	Config config;
	String cache_directory;
	Stats stats;
	CategoryStats image_stats;
	CategoryStats model_stats;
	CategoryStats video_stats;
	CategoryStats audio_stats;
	CategoryStats sidecar_stats;
	Vector<String> warnings;
	bool ffmpeg_checked = false;
	bool ffmpeg_available = false;
	String ffmpeg_version;
	bool ffmpeg_warning_emitted = false;

	static bool _is_internal_metadata(const String &p_path);
	static bool _is_binary_resource_path(const String &p_path);
	static bool _is_rscc(const Vector<uint8_t> &p_data);
	static bool _has_magic(const Vector<uint8_t> &p_data, const char *p_magic);
	static void _append_u32(Vector<uint8_t> &r_data, uint32_t p_value);
	static bool _read_u32(const Vector<uint8_t> &p_data, int p_offset, uint32_t &r_value);
	static Error _unwrap_rscc(const Vector<uint8_t> &p_data, Vector<uint8_t> &r_raw);
	static Error _wrap_rscc(const Vector<uint8_t> &p_raw, Vector<uint8_t> &r_data);

	String _cache_key(const String &p_path, const String &p_type, const HashSet<String> &p_features, const Vector<uint8_t> &p_data) const;
	bool _load_cached(const String &p_key, uint64_t p_original_size, Vector<uint8_t> &r_data);
	void _store_cached(const String &p_key, const Vector<uint8_t> &p_data);
	Error _transform_binary_resource(const String &p_path, Vector<uint8_t> &r_data);
	Error _transform_ctex(const String &p_path, Vector<uint8_t> &r_data);
	Error _transform_mesh_resource(const String &p_path, Vector<uint8_t> &r_data);
	Error _transform_audio_resource(const String &p_path, Vector<uint8_t> &r_data);
	Error _transform_video(const String &p_path, Vector<uint8_t> &r_data);
	Error _check_ffmpeg();
	String _make_temp_path(const String &p_extension, const Vector<uint8_t> &p_data) const;
	void _record_skipped(CategoryStats &r_category);
	void _record_transformed(CategoryStats &r_category, uint64_t p_original, uint64_t p_compressed);

public:
	WebAssetCompressor() = default;
	explicit WebAssetCompressor(const Config &p_config) : config(p_config) {}

	void set_config(const Config &p_config) { config = p_config; }
	const Config &get_config() const { return config; }
	void set_cache_directory(const String &p_directory) { cache_directory = p_directory; }
	const Stats &get_stats() const { return stats; }
	const Vector<String> &get_warnings() const { return warnings; }
	String get_summary() const;
	void reset_stats();

	Error transform_export_file(const String &p_path, const String &p_type, const HashSet<String> &p_features, Vector<uint8_t> &r_data);
	Error precompress_file_gzip(const String &p_src_path, uint64_t &r_original_size, uint64_t &r_gzip_size);
};
