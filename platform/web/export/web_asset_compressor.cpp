/**************************************************************************/
/*  web_asset_compressor.cpp                                              */
/**************************************************************************/

#include "web_asset_compressor.h"

#include "core/crypto/crypto_core.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/file_access_memory.h"
#include "core/io/resource_format_binary.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_saver.h"
#include "core/os/os.h"
#include "editor/file_system/editor_paths.h"
#include "scene/resources/audio_stream_wav.h"
#include "scene/resources/compressed_texture.h"
#include "scene/resources/surface_tool.h"
#include "scene/resources/mesh.h"

#include <cstring>

static bool _web_write_bytes(const String &p_path, const Vector<uint8_t> &p_data) {
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE);
	if (file.is_null()) {
		return false;
	}
	return file->store_buffer(p_data.ptr(), p_data.size());
}

// Adjusts absolute file offsets inside a post-"RSRC" binary resource payload by -4 so they
// match FileAccessCompressed's 0-based stream positions used by "RSCC" resources.
static bool _adjust_rsrc_offsets_for_rscc(Vector<uint8_t> &r_payload) {
	const uint64_t total_size = uint64_t(r_payload.size());
	uint64_t pos = 0;

	auto read_u32 = [&](uint32_t &r_val) -> bool {
		if (pos + 4 > total_size) {
			return false;
		}
		const uint8_t *p = r_payload.ptr() + pos;
		r_val = uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
		pos += 4;
		return true;
	};
	auto read_u64_at = [&](uint64_t p_at, uint64_t &r_val) -> bool {
		if (p_at + 8 > total_size) {
			return false;
		}
		const uint8_t *p = r_payload.ptr() + p_at;
		r_val = uint64_t(p[0]) | (uint64_t(p[1]) << 8) | (uint64_t(p[2]) << 16) | (uint64_t(p[3]) << 24) |
				(uint64_t(p[4]) << 32) | (uint64_t(p[5]) << 40) | (uint64_t(p[6]) << 48) | (uint64_t(p[7]) << 56);
		return true;
	};
	auto write_u64_at = [&](uint64_t p_at, uint64_t p_val) {
		uint8_t *p = r_payload.ptrw() + p_at;
		for (int i = 0; i < 8; i++) {
			p[i] = uint8_t(p_val >> (i * 8));
		}
	};
	auto skip_unicode_string = [&]() -> bool {
		uint32_t len = 0;
		if (!read_u32(len) || pos + uint64_t(len) > total_size) {
			return false;
		}
		pos += uint64_t(len);
		return true;
	};

	uint32_t big_endian = 0;
	uint32_t use_real64 = 0;
	uint32_t ver_major = 0;
	uint32_t ver_minor = 0;
	uint32_t ver_format = 0;
	if (!read_u32(big_endian) || !read_u32(use_real64) || !read_u32(ver_major) || !read_u32(ver_minor) || !read_u32(ver_format)) {
		return false;
	}
	if (big_endian != 0) {
		return false;
	}
	if (!skip_unicode_string()) { // resource type
		return false;
	}
	const uint64_t importmd_pos = pos;
	uint64_t importmd_ofs = 0;
	if (!read_u64_at(importmd_pos, importmd_ofs)) {
		return false;
	}
	pos += 8;
	if (importmd_ofs > 0) {
		if (importmd_ofs < 4 || importmd_ofs - 4 >= total_size) {
			return false;
		}
		write_u64_at(importmd_pos, importmd_ofs - 4);
	}

	uint32_t flags = 0;
	if (!read_u32(flags)) {
		return false;
	}
	if (pos + 8 > total_size) { // uid
		return false;
	}
	pos += 8;

	if (flags & ResourceFormatSaverBinaryInstance::FORMAT_FLAG_HAS_SCRIPT_CLASS) {
		if (!skip_unicode_string()) {
			return false;
		}
	}

	const uint64_t reserved_bytes = uint64_t(ResourceFormatSaverBinaryInstance::RESERVED_FIELDS) * 4;
	if (pos + reserved_bytes > total_size) {
		return false;
	}
	pos += reserved_bytes;

	uint32_t string_table_size = 0;
	if (!read_u32(string_table_size)) {
		return false;
	}
	for (uint32_t i = 0; i < string_table_size; i++) {
		if (!skip_unicode_string()) {
			return false;
		}
	}

	const bool using_uids = (flags & ResourceFormatSaverBinaryInstance::FORMAT_FLAG_UIDS) != 0;
	uint32_t ext_resources_size = 0;
	if (!read_u32(ext_resources_size)) {
		return false;
	}
	for (uint32_t i = 0; i < ext_resources_size; i++) {
		if (!skip_unicode_string() || !skip_unicode_string()) {
			return false;
		}
		if (using_uids) {
			if (pos + 8 > total_size) {
				return false;
			}
			pos += 8;
		}
	}

	uint32_t int_resources_size = 0;
	if (!read_u32(int_resources_size)) {
		return false;
	}
	for (uint32_t i = 0; i < int_resources_size; i++) {
		if (!skip_unicode_string()) {
			return false;
		}
		const uint64_t ofs_pos = pos;
		uint64_t int_ofs = 0;
		if (!read_u64_at(ofs_pos, int_ofs)) {
			return false;
		}
		pos += 8;
		if (int_ofs < 4 || int_ofs - 4 >= total_size) {
			return false;
		}
		write_u64_at(ofs_pos, int_ofs - 4);
	}
	return true;
}

WebAssetCompressor::Config WebAssetCompressor::Config::for_preset(Preset p_preset) {
	Config config;
	config.preset = p_preset;
	config.cache_enabled = true;
	config.preserve_progressive_mips = true;
	config.skip_normal_maps = true;

	switch (p_preset) {
		case PRESET_LOSSLESS: {
			config.image_mode = IMAGE_WEBP_LOSSLESS;
			config.compress_binary_resources = true;
			config.optimize_meshes = MESH_OPT_LOSSLESS;
			config.wav_mode = WAV_LOSSLESS_ZSTD;
			config.precompress_gzip = true;
		} break;
		case PRESET_NEAR_LOSSLESS: {
			config.image_mode = IMAGE_AUTO_WEBP_BASIS;
			config.compress_binary_resources = true;
			config.optimize_meshes = MESH_OPT_NEAR_LOSSLESS;
			config.video_mode = VIDEO_THEORA_FFMPEG;
			config.wav_mode = WAV_QOA;
			config.precompress_gzip = true;
		} break;
		case PRESET_CUSTOM: {
		} break;
		case PRESET_DISABLED: {
			config.image_mode = IMAGE_KEEP;
			config.optimize_meshes = MESH_OPT_DISABLED;
			config.video_mode = VIDEO_DISABLED;
			config.wav_mode = WAV_KEEP;
			config.compress_binary_resources = false;
			config.precompress_gzip = false;
		} break;
	}

	return config;
}

bool WebAssetCompressor::_is_internal_metadata(const String &p_path) {
	const String path = p_path.simplify_path();
	return path.ends_with(".import") || path.ends_with(".remap") ||
			path.ends_with("/project.binary") || path == "project.binary" ||
			path.ends_with("/uid_cache.bin") || path == "uid_cache.bin" ||
			path.ends_with("/global_script_class_cache.cfg") || path == "global_script_class_cache.cfg";
}

bool WebAssetCompressor::_is_binary_resource_path(const String &p_path) {
	const String extension = p_path.get_extension().to_lower();
	return extension == "scn" || extension == "res" || extension == "mesh" || extension == "anim" ||
			extension == "material" || extension == "lmbake" || extension == "tres" || extension == "sample";
}

bool WebAssetCompressor::_has_magic(const Vector<uint8_t> &p_data, const char *p_magic) {
	if (p_data.size() < 4) {
		return false;
	}
	return p_data[0] == uint8_t(p_magic[0]) && p_data[1] == uint8_t(p_magic[1]) && p_data[2] == uint8_t(p_magic[2]) && p_data[3] == uint8_t(p_magic[3]);
}

bool WebAssetCompressor::_is_rscc(const Vector<uint8_t> &p_data) {
	return _has_magic(p_data, "RSCC");
}

void WebAssetCompressor::_append_u32(Vector<uint8_t> &r_data, uint32_t p_value) {
	const int offset = r_data.size();
	r_data.resize(offset + 4);
	r_data.write[offset + 0] = uint8_t(p_value);
	r_data.write[offset + 1] = uint8_t(p_value >> 8);
	r_data.write[offset + 2] = uint8_t(p_value >> 16);
	r_data.write[offset + 3] = uint8_t(p_value >> 24);
}

bool WebAssetCompressor::_read_u32(const Vector<uint8_t> &p_data, int p_offset, uint32_t &r_value) {
	if (p_offset < 0 || p_offset + 4 > p_data.size()) {
		return false;
	}
	r_value = uint32_t(p_data[p_offset + 0]) | (uint32_t(p_data[p_offset + 1]) << 8) | (uint32_t(p_data[p_offset + 2]) << 16) | (uint32_t(p_data[p_offset + 3]) << 24);
	return true;
}

Error WebAssetCompressor::_unwrap_rscc(const Vector<uint8_t> &p_data, Vector<uint8_t> &r_raw) {
	uint32_t mode = 0;
	uint32_t block_size = 0;
	uint32_t total_size = 0;
	if (!_is_rscc(p_data) || !_read_u32(p_data, 4, mode) || !_read_u32(p_data, 8, block_size) || !_read_u32(p_data, 12, total_size) || block_size == 0) {
		return ERR_FILE_CORRUPT;
	}

	const uint64_t block_count = uint64_t(total_size) / block_size + 1;
	const uint64_t table_end = 16 + block_count * 4;
	if (table_end > uint64_t(p_data.size())) {
		return ERR_FILE_CORRUPT;
	}

	r_raw.resize(total_size);
	uint64_t source_offset = table_end;
	uint64_t destination_offset = 0;
	for (uint64_t block = 0; block < block_count; block++) {
		uint32_t compressed_size = 0;
		if (!_read_u32(p_data, 16 + int(block * 4), compressed_size) || source_offset + compressed_size > uint64_t(p_data.size())) {
			return ERR_FILE_CORRUPT;
		}
		const uint32_t raw_size = block == block_count - 1 ? total_size % block_size : block_size;
		if (raw_size > 0) {
			const int64_t decoded = Compression::decompress(r_raw.ptrw() + destination_offset, raw_size, p_data.ptr() + source_offset, compressed_size, Compression::Mode(mode));
			if (decoded != raw_size) {
				return ERR_FILE_CORRUPT;
			}
		}
		source_offset += compressed_size;
		destination_offset += raw_size;
	}

	if (source_offset + 4 > uint64_t(p_data.size()) || p_data[source_offset + 0] != 'R' || p_data[source_offset + 1] != 'S' || p_data[source_offset + 2] != 'C' || p_data[source_offset + 3] != 'C') {
		return ERR_FILE_CORRUPT;
	}
	return OK;
}

Error WebAssetCompressor::_wrap_rscc(const Vector<uint8_t> &p_raw, Vector<uint8_t> &r_data) {
	constexpr uint32_t block_size = 4096;
	const uint64_t block_count = uint64_t(p_raw.size()) / block_size + 1;
	Vector<uint32_t> block_sizes;
	Vector<Vector<uint8_t>> blocks;
	block_sizes.resize(int(block_count));
	blocks.resize(int(block_count));

	for (uint64_t block = 0; block < block_count; block++) {
		const uint32_t raw_size = block == block_count - 1 ? uint32_t(p_raw.size() % block_size) : block_size;
		const int64_t max_compressed_size = Compression::get_max_compressed_buffer_size(raw_size, Compression::MODE_ZSTD);
		if (max_compressed_size < 0 || max_compressed_size > INT32_MAX || blocks.write[int(block)].resize(int(max_compressed_size)) != OK) {
			return ERR_OUT_OF_MEMORY;
		}
		const uint8_t *source = raw_size ? p_raw.ptr() + block * block_size : nullptr;
		const int64_t compressed_size = Compression::compress(blocks.write[int(block)].ptrw(), source, raw_size, Compression::MODE_ZSTD);
		if (compressed_size < 0 || compressed_size > UINT32_MAX) {
			return ERR_FILE_CANT_WRITE;
		}
		blocks.write[int(block)].resize(int(compressed_size));
		block_sizes.write[int(block)] = uint32_t(compressed_size);
	}

	r_data.clear();
	const uint8_t magic[4] = { 'R', 'S', 'C', 'C' };
	r_data.resize(4);
	memcpy(r_data.ptrw(), magic, 4);
	_append_u32(r_data, Compression::MODE_ZSTD);
	_append_u32(r_data, block_size);
	_append_u32(r_data, p_raw.size());
	for (int i = 0; i < block_sizes.size(); i++) {
		_append_u32(r_data, block_sizes[i]);
	}
	for (int i = 0; i < blocks.size(); i++) {
		r_data.append_array(blocks[i]);
	}
	const int magic_offset = r_data.size();
	r_data.resize(magic_offset + 4);
	memcpy(r_data.ptrw() + magic_offset, magic, 4);
	return OK;
}

String WebAssetCompressor::_cache_key(const String &p_path, const String &p_type, const HashSet<String> &p_features, const Vector<uint8_t> &p_data) const {
	String settings = "web_asset_compressor_v3|" + itos(config.preset) + "|" + itos(config.cache_enabled) + "|" +
			itos(config.image_mode) + "|" + rtos(config.image_quality) + "|" + itos(config.image_max_size) + "|" +
			itos(config.preserve_progressive_mips) + "|" + itos(config.skip_normal_maps) + "|" +
			itos(config.compress_binary_resources) + "|" + itos(config.optimize_meshes) + "|" + rtos(config.mesh_simplify_ratio) + "|" +
			itos(config.video_mode) + "|" + itos(config.video_quality) + "|" + itos(config.video_max_height) + "|" +
			config.ffmpeg_path + "|" + ffmpeg_version + "|" + itos(config.wav_mode) + "|" + itos(config.wav_min_size_kb) + "|" +
			itos(config.precompress_gzip) + "|" + p_path + "|" + p_type;
	Vector<String> feature_list;
	for (const String &feature : p_features) {
		feature_list.push_back(feature);
	}
	feature_list.sort();
	for (const String &feature : feature_list) {
		settings += "|" + feature;
	}
	CharString encoded = settings.utf8();
	Vector<uint8_t> material;
	material.resize(encoded.length() + p_data.size());
	memcpy(material.ptrw(), encoded.get_data(), encoded.length());
	if (!p_data.is_empty()) {
		memcpy(material.ptrw() + encoded.length(), p_data.ptr(), p_data.size());
	}
	unsigned char hash[32];
	ERR_FAIL_COND_V(CryptoCore::sha256(material.ptr(), material.size(), hash) != OK, String());
	return String::hex_encode_buffer(hash, 32);
}

bool WebAssetCompressor::_load_cached(const String &p_key, uint64_t p_original_size, Vector<uint8_t> &r_data) {
	if (!config.cache_enabled || cache_directory.is_empty() || p_key.is_empty()) {
		return false;
	}
	const String path = cache_directory.path_join(p_key + ".bin");
	if (!FileAccess::exists(path)) {
		return false;
	}
	r_data = FileAccess::get_file_as_bytes(path);
	if (r_data.is_empty() || uint64_t(r_data.size()) >= p_original_size) {
		r_data.clear();
		return false;
	}
	stats.cached++;
	return true;
}

void WebAssetCompressor::_store_cached(const String &p_key, const Vector<uint8_t> &p_data) {
	if (!config.cache_enabled || cache_directory.is_empty() || p_key.is_empty() || p_data.is_empty()) {
		return;
	}
	if (DirAccess::make_dir_recursive_absolute(cache_directory) != OK) {
		return;
	}
	Ref<FileAccess> file = FileAccess::open(cache_directory.path_join(p_key + ".bin"), FileAccess::WRITE);
	if (file.is_valid()) {
		file->store_buffer(p_data.ptr(), p_data.size());
	}
}

Error WebAssetCompressor::_transform_binary_resource(const String &p_path, Vector<uint8_t> &r_data) {
	const String extension = p_path.get_extension().to_lower();
	if ((!config.compress_binary_resources && !(extension == "sample" && config.wav_mode == WAV_LOSSLESS_ZSTD)) || !_is_binary_resource_path(p_path) || r_data.is_empty()) {
		return OK;
	}

	Vector<uint8_t> raw;
	if (_has_magic(r_data, "RSRC")) {
		// ResourceLoaderBinary reads the 4-byte "RSRC"/"RSCC" magic first and then
		// expects FileAccessCompressed to decompress starting at the post-magic payload.
		const int payload_size = r_data.size() - 4;
		if (payload_size <= 0) {
			return OK;
		}
		raw.resize(payload_size);
		memcpy(raw.ptrw(), r_data.ptr() + 4, payload_size);
		if (!_adjust_rsrc_offsets_for_rscc(raw)) {
			return OK;
		}
	} else if (_is_rscc(r_data)) {
		Error err = _unwrap_rscc(r_data, raw);
		if (err != OK) {
			return OK;
		}
	} else {
		return OK;
	}

	Vector<uint8_t> compressed;
	Error err = _wrap_rscc(raw, compressed);
	if (err != OK) {
		return err;
	}
	if (compressed.size() >= r_data.size()) {
		return OK;
	}
	CategoryStats &target_stats = (extension == "sample") ? audio_stats : model_stats;
	_record_transformed(target_stats, r_data.size(), compressed.size());
	r_data = compressed;
	return OK;
}

void WebAssetCompressor::_record_skipped(CategoryStats &r_category) {
	r_category.skipped++;
	stats.skipped++;
}

void WebAssetCompressor::_record_transformed(CategoryStats &r_category, uint64_t p_original, uint64_t p_compressed) {
	r_category.transformed++;
	r_category.original_bytes += p_original;
	r_category.compressed_bytes += p_compressed;
	stats.transformed++;
	stats.original_bytes += p_original;
	stats.compressed_bytes += p_compressed;
}

String WebAssetCompressor::_make_temp_path(const String &p_extension, const Vector<uint8_t> &p_data) const {
	String directory = EditorPaths::get_singleton() ? EditorPaths::get_singleton()->get_temp_dir() : OS::get_singleton()->get_cache_path();
	const String stem = "web_asset_" + itos(p_data.size()) + "_" + itos(OS::get_singleton()->get_ticks_usec());
	return directory.path_join(stem + p_extension);
}

Error WebAssetCompressor::_transform_ctex(const String &p_path, Vector<uint8_t> &r_data) {
	if (p_path.get_extension().to_lower() != "ctex" || config.image_mode == IMAGE_KEEP || r_data.size() < 52 || !_has_magic(r_data, "GST2")) {
		return OK;
	}

	auto read_u32_at = [&](int p_offset, uint32_t &r_value) {
		return _read_u32(r_data, p_offset, r_value);
	};
	uint32_t version = 0;
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t flags = 0;
	uint32_t limit = 0;
	uint32_t data_format = 0;
	uint32_t image_format = 0;
	// Outer GST2 header is 36 bytes (magic + version + width + height + flags + limit + 3 reserved u32s).
	// Nested payload starts at byte 36: data_format(u32@36), width(u16@40), height(u16@42), mipmaps(u32@44), image_format(u32@48).
	if (!read_u32_at(4, version) || !read_u32_at(8, width) || !read_u32_at(12, height) || !read_u32_at(16, flags) ||
			!read_u32_at(20, limit) || !read_u32_at(36, data_format) || !read_u32_at(48, image_format)) {
		return ERR_FILE_CORRUPT;
	}
	if (version != CompressedTexture2D::FORMAT_VERSION || width == 0 || height == 0) {
		return ERR_FILE_CORRUPT;
	}

	const Image::Format format = Image::Format(image_format);
	const bool hdr_or_float = format == Image::FORMAT_RF || format == Image::FORMAT_RGF || format == Image::FORMAT_RGBF ||
			format == Image::FORMAT_RGBAF || format == Image::FORMAT_RH || format == Image::FORMAT_RGH ||
			format == Image::FORMAT_RGBH || format == Image::FORMAT_RGBAH || format == Image::FORMAT_RGBE9995 ||
			format == Image::FORMAT_BPTC_RGBFU || format == Image::FORMAT_BPTC_RGBF;
	const bool normal_format = format == Image::FORMAT_RGTC_RG || format == Image::FORMAT_DXT5_RA_AS_RG;
	// Note: FORMAT_BIT_DETECT_NORMAL means "not yet detected as a normal map" (set on ordinary
	// albedo textures with compress/normal_map=Detect and cleared once imported as a normal map).
	if (hdr_or_float || (config.skip_normal_maps && normal_format)) {
		return OK;
	}

	const bool has_mipmaps = (flags & CompressedTexture2D::FORMAT_BIT_HAS_MIPMAPS) != 0;
	const bool needs_resize = config.image_max_size > 0 && (width > uint32_t(config.image_max_size) || height > uint32_t(config.image_max_size));
	if (config.preserve_progressive_mips && data_format == CompressedTexture2D::DATA_FORMAT_IMAGE && has_mipmaps && !needs_resize) {
		return OK;
	}

	Ref<FileAccessMemory> memory;
	memory.instantiate();
	if (memory->open_custom(r_data.ptr(), r_data.size()) != OK) {
		return ERR_FILE_CORRUPT;
	}
	memory->seek(36);
	if ((data_format == CompressedTexture2D::DATA_FORMAT_WEBP && !Image::webp_unpacker) ||
			(data_format == CompressedTexture2D::DATA_FORMAT_BASIS_UNIVERSAL && !Image::basis_universal_unpacker)) {
		return OK;
	}
	Ref<Image> image = CompressedTexture2D::load_image_from_file(memory, 0);
	if (image.is_null() || image->is_empty()) {
		return OK;
	}
	const bool had_mipmaps = image->has_mipmaps() || has_mipmaps;
	if (image->is_compressed() && image->decompress() != OK) {
		return OK;
	}
	if (needs_resize) {
		const float scale = MIN(float(config.image_max_size) / float(image->get_width()), float(config.image_max_size) / float(image->get_height()));
		const int new_width = MAX(1, int(Math::floor(image->get_width() * scale)));
		const int new_height = MAX(1, int(Math::floor(image->get_height() * scale)));
		image->clear_mipmaps();
		image->resize(new_width, new_height, Image::INTERPOLATE_LANCZOS);
		if (had_mipmaps) {
			image->generate_mipmaps(false);
		}
	} else if (had_mipmaps && !image->has_mipmaps()) {
		image->generate_mipmaps(false);
	}

	ImageMode mode = config.image_mode;
	if (mode == IMAGE_AUTO_WEBP_BASIS) {
		mode = image->has_mipmaps() && Image::basis_universal_packer ? IMAGE_BASIS_UASTC : IMAGE_WEBP_LOSSY;
	}
	if ((mode == IMAGE_WEBP_LOSSLESS || mode == IMAGE_WEBP_LOSSY) && (image->get_width() > 16383 || image->get_height() > 16383)) {
		return OK;
	}
	Vector<uint8_t> payload;
	uint32_t encoded_format = image->get_format();
	if (mode == IMAGE_WEBP_LOSSLESS || (mode == IMAGE_WEBP_LOSSY && config.image_quality >= 0.999f)) {
		if (!Image::webp_lossless_packer) {
			return OK;
		}
		const int mip_count = image->get_mipmap_count();
		Vector<Vector<uint8_t>> mips;
		mips.resize(mip_count + 1);
		for (int i = 0; i <= mip_count; i++) {
			mips.write[i] = Image::webp_lossless_packer(i ? image->get_image_from_mipmap(i) : image);
			if (mips[i].is_empty()) {
				return OK;
			}
		}
		Vector<uint8_t> nested;
		_append_u32(nested, CompressedTexture2D::DATA_FORMAT_WEBP);
		nested.resize(nested.size() + 2);
		nested.write[4] = uint8_t(image->get_width());
		nested.write[5] = uint8_t(image->get_width() >> 8);
		nested.resize(nested.size() + 2);
		nested.write[6] = uint8_t(image->get_height());
		nested.write[7] = uint8_t(image->get_height() >> 8);
		_append_u32(nested, mip_count);
		_append_u32(nested, encoded_format);
		for (int i = 0; i < mips.size(); i++) {
			_append_u32(nested, mips[i].size());
			nested.append_array(mips[i]);
		}
		payload = nested;
	} else if (mode == IMAGE_WEBP_LOSSY) {
		if (!Image::webp_lossy_packer) {
			return OK;
		}
		const int mip_count = image->get_mipmap_count();
		Vector<uint8_t> nested;
		_append_u32(nested, CompressedTexture2D::DATA_FORMAT_WEBP);
		nested.resize(nested.size() + 2);
		nested.write[4] = uint8_t(image->get_width());
		nested.write[5] = uint8_t(image->get_width() >> 8);
		nested.resize(nested.size() + 2);
		nested.write[6] = uint8_t(image->get_height());
		nested.write[7] = uint8_t(image->get_height() >> 8);
		_append_u32(nested, mip_count);
		_append_u32(nested, encoded_format);
		for (int i = 0; i <= mip_count; i++) {
			Vector<uint8_t> mip = Image::webp_lossy_packer(i ? image->get_image_from_mipmap(i) : image, config.image_quality);
			if (mip.is_empty()) {
				return OK;
			}
			_append_u32(nested, mip.size());
			nested.append_array(mip);
		}
		payload = nested;
	} else if (mode == IMAGE_BASIS_UASTC || mode == IMAGE_BASIS_ETC1S) {
		if (!Image::basis_universal_packer) {
			return OK;
		}
		// This branch is deliberately conservative: this tree's registered
		// Basis packer exposes UASTC only, with no ETC1S parameter.
		Image::BasisUniversalPackerParams params;
		params.uastc_level = mode == IMAGE_BASIS_ETC1S ? 4 : 0;
		params.rdo_quality_loss = mode == IMAGE_BASIS_ETC1S ? 1.0f : 0.0f;
		Vector<uint8_t> encoded = Image::basis_universal_packer(image, image->detect_used_channels(), params);
		if (encoded.is_empty()) {
			return OK;
		}
		_append_u32(payload, CompressedTexture2D::DATA_FORMAT_BASIS_UNIVERSAL);
		payload.resize(payload.size() + 2);
		payload.write[4] = uint8_t(image->get_width());
		payload.write[5] = uint8_t(image->get_width() >> 8);
		payload.resize(payload.size() + 2);
		payload.write[6] = uint8_t(image->get_height());
		payload.write[7] = uint8_t(image->get_height() >> 8);
		_append_u32(payload, image->get_mipmap_count());
		_append_u32(payload, encoded_format);
		_append_u32(payload, encoded.size());
		payload.append_array(encoded);
	} else {
		return OK;
	}

	Vector<uint8_t> transformed;
	const uint8_t gst2[4] = { 'G', 'S', 'T', '2' };
	transformed.resize(4);
	memcpy(transformed.ptrw(), gst2, 4);
	_append_u32(transformed, CompressedTexture2D::FORMAT_VERSION);
	_append_u32(transformed, width);
	_append_u32(transformed, height);
	_append_u32(transformed, flags & ~CompressedTexture2D::FORMAT_BIT_STREAM);
	_append_u32(transformed, limit);
	_append_u32(transformed, 0);
	_append_u32(transformed, 0);
	_append_u32(transformed, 0);
	transformed.append_array(payload);
	if (transformed.is_empty() || (transformed.size() >= r_data.size() && !needs_resize)) {
		return OK;
	}
	_record_transformed(image_stats, r_data.size(), transformed.size());
	r_data = transformed;
	return OK;
}

Error WebAssetCompressor::_transform_mesh_resource(const String &p_path, Vector<uint8_t> &r_data) {
	const String extension = p_path.get_extension().to_lower();
	if (config.optimize_meshes == MESH_OPT_DISABLED || extension != "mesh") {
		return OK;
	}

	const String input_path = _make_temp_path(".mesh", r_data);
	const String output_path = input_path + ".out.mesh";
	if (!_web_write_bytes(input_path, r_data)) {
		return OK;
	}
	Error load_error = OK;
	Ref<Resource> loaded = ResourceLoader::load(input_path, "ArrayMesh", ResourceLoader::CACHE_MODE_IGNORE, &load_error);
	Ref<ArrayMesh> source = loaded;
	if (load_error != OK || source.is_null() || source->get_blend_shape_count() != 0) {
		DirAccess::remove_absolute(input_path);
		return OK;
	}

	Ref<ArrayMesh> optimized;
	optimized.instantiate();
	optimized->set_blend_shape_mode(source->get_blend_shape_mode());
	bool changed = false;
	for (int surface_idx = 0; surface_idx < source->get_surface_count(); surface_idx++) {
		const BitField<Mesh::ArrayFormat> format = source->surface_get_format(surface_idx);
		if (source->surface_get_primitive_type(surface_idx) != Mesh::PRIMITIVE_TRIANGLES ||
				(format & Mesh::ARRAY_FORMAT_BONES) || (format & Mesh::ARRAY_FORMAT_WEIGHTS) || (format & Mesh::ARRAY_FLAG_USE_2D_VERTICES)) {
			DirAccess::remove_absolute(input_path);
			return OK;
		}
		Array arrays = source->surface_get_arrays(surface_idx);
		if (arrays.size() <= Mesh::ARRAY_VERTEX || arrays[Mesh::ARRAY_VERTEX].get_type() != Variant::PACKED_VECTOR3_ARRAY ||
				arrays[Mesh::ARRAY_INDEX].get_type() != Variant::PACKED_INT32_ARRAY) {
			DirAccess::remove_absolute(input_path);
			return OK;
		}
		PackedVector3Array vertices = arrays[Mesh::ARRAY_VERTEX];
		PackedInt32Array indices = arrays[Mesh::ARRAY_INDEX];
		if (vertices.is_empty() || indices.is_empty() || indices.size() % 3 != 0) {
			DirAccess::remove_absolute(input_path);
			return OK;
		}

		SurfaceTool tool;
		tool.create_from_arrays(arrays, Mesh::PRIMITIVE_TRIANGLES);
		if (SurfaceTool::optimize_vertex_cache_func) {
			tool.optimize_indices_for_cache();
			changed = true;
		}
		Array optimized_arrays = tool.commit_to_arrays();
		if (config.optimize_meshes == MESH_OPT_NEAR_LOSSLESS && config.mesh_simplify_ratio > 0.0f && SurfaceTool::simplify_func) {
			const int target_count = MAX(3, int(indices.size() * (1.0f - CLAMP(config.mesh_simplify_ratio, 0.0f, 0.9f))));
			if (target_count < indices.size()) {
				Vector<int> lod = tool.generate_lod(0.0f, target_count);
				if (!lod.is_empty()) {
					PackedInt32Array simplified;
					simplified.resize(lod.size());
					for (int i = 0; i < lod.size(); i++) {
						simplified.write[i] = lod[i];
					}
					optimized_arrays[Mesh::ARRAY_INDEX] = simplified;
					changed = true;
				}
			}
		}
		BitField<Mesh::ArrayFormat> save_flags = 0;
		if (config.optimize_meshes == MESH_OPT_NEAR_LOSSLESS && !(format & Mesh::ARRAY_FLAG_COMPRESS_ATTRIBUTES)) {
			// The renderer's documented packing flag is safe here because this
			// path already rejected skinning and 2D vertex layouts.
			save_flags = Mesh::ARRAY_FLAG_COMPRESS_ATTRIBUTES;
			changed = true;
		}
		optimized->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, optimized_arrays, TypedArray<Array>(), source->surface_get_lods(surface_idx), save_flags);
		optimized->surface_set_material(surface_idx, source->surface_get_material(surface_idx));
		optimized->surface_set_name(surface_idx, source->surface_get_name(surface_idx));
	}
	optimized->set_custom_aabb(source->get_custom_aabb());
	if (!changed || ResourceSaver::save(optimized, output_path, ResourceSaver::FLAG_COMPRESS) != OK) {
		DirAccess::remove_absolute(input_path);
		DirAccess::remove_absolute(output_path);
		return OK;
	}
	Vector<uint8_t> output = FileAccess::get_file_as_bytes(output_path);
	DirAccess::remove_absolute(input_path);
	DirAccess::remove_absolute(output_path);
	if (output.is_empty() || output.size() >= r_data.size()) {
		return OK;
	}
	_record_transformed(model_stats, r_data.size(), output.size());
	r_data = output;
	return OK;
}

Error WebAssetCompressor::_transform_audio_resource(const String &p_path, Vector<uint8_t> &r_data) {
	const String extension = p_path.get_extension().to_lower();
	if (extension != "sample" || config.wav_mode == WAV_KEEP || uint64_t(r_data.size()) < uint64_t(MAX(0, config.wav_min_size_kb)) * 1024) {
		return OK;
	}
	if (config.wav_mode == WAV_LOSSLESS_ZSTD) {
		return OK;
	}

	const String input_path = _make_temp_path(".sample", r_data);
	const String wav_path = input_path + ".wav";
	const String output_path = input_path + ".out.sample";
	if (!_web_write_bytes(input_path, r_data)) {
		return OK;
	}
	Error load_error = OK;
	Ref<Resource> loaded = ResourceLoader::load(input_path, "AudioStreamWAV", ResourceLoader::CACHE_MODE_IGNORE, &load_error);
	AudioStreamWAV *source = loaded.is_valid() ? Object::cast_to<AudioStreamWAV>(loaded.ptr()) : nullptr;
	if (load_error != OK || source == nullptr || (source->get_format() != AudioStreamWAV::FORMAT_8_BITS && source->get_format() != AudioStreamWAV::FORMAT_16_BITS) || source->save_to_wav(wav_path) != OK) {
		DirAccess::remove_absolute(input_path);
		DirAccess::remove_absolute(wav_path);
		return OK;
	}
	Dictionary options;
	options["compress/mode"] = config.wav_mode == WAV_QOA ? 2 : 1;
	Ref<AudioStreamWAV> compressed = AudioStreamWAV::load_from_file(wav_path, options);
	if (compressed.is_null()) {
		DirAccess::remove_absolute(input_path);
		DirAccess::remove_absolute(wav_path);
		return OK;
	}
	compressed->set_mix_rate(source->get_mix_rate());
	compressed->set_stereo(source->is_stereo());
	compressed->set_loop_mode(source->get_loop_mode());
	compressed->set_loop_begin(source->get_loop_begin());
	compressed->set_loop_end(source->get_loop_end());
	const BitField<ResourceSaver::SaverFlags> save_flags = config.compress_binary_resources ? ResourceSaver::FLAG_COMPRESS : 0;
	if (ResourceSaver::save(compressed, output_path, save_flags) != OK) {
		DirAccess::remove_absolute(input_path);
		DirAccess::remove_absolute(wav_path);
		return OK;
	}
	Vector<uint8_t> output = FileAccess::get_file_as_bytes(output_path);
	DirAccess::remove_absolute(input_path);
	DirAccess::remove_absolute(wav_path);
	DirAccess::remove_absolute(output_path);
	if (output.is_empty() || output.size() >= r_data.size()) {
		return OK;
	}
	_record_transformed(audio_stats, r_data.size(), output.size());
	r_data = output;
	return OK;
}

Error WebAssetCompressor::_check_ffmpeg() {
	if (ffmpeg_checked) {
		return ffmpeg_available ? OK : ERR_UNAVAILABLE;
	}
	ffmpeg_checked = true;
	const String executable = config.ffmpeg_path.is_empty() ? "ffmpeg" : config.ffmpeg_path;
	List<String> args;
	args.push_back("-version");
	String output;
	int exit_code = -1;
	const Error err = OS::get_singleton()->execute(executable, args, &output, &exit_code, true);
	if (err == OK && exit_code == 0) {
		ffmpeg_available = true;
		ffmpeg_version = output.get_slice("\n", 0).strip_edges();
		return OK;
	}
	if (!ffmpeg_warning_emitted) {
		warnings.push_back("FFmpeg was not found; .ogv video compression was skipped.");
		ffmpeg_warning_emitted = true;
	}
	return ERR_UNAVAILABLE;
}

Error WebAssetCompressor::_transform_video(const String &p_path, Vector<uint8_t> &r_data) {
	if (p_path.get_extension().to_lower() != "ogv" || config.video_mode != VIDEO_THEORA_FFMPEG || _check_ffmpeg() != OK) {
		return OK;
	}
	const String input_path = _make_temp_path(".ogv", r_data);
	const String output_path = input_path + ".out.ogv";
	if (!_web_write_bytes(input_path, r_data)) {
		return OK;
	}
	const String executable = config.ffmpeg_path.is_empty() ? "ffmpeg" : config.ffmpeg_path;
	List<String> args;
	args.push_back("-y");
	args.push_back("-hide_banner");
	args.push_back("-loglevel");
	args.push_back("error");
	args.push_back("-i");
	args.push_back(input_path);
	args.push_back("-c:v");
	args.push_back("libtheora");
	args.push_back("-q:v");
	args.push_back(itos(CLAMP(config.video_quality, 1, 10)));
	args.push_back("-c:a");
	args.push_back("libvorbis");
	args.push_back("-q:a");
	args.push_back("5");
	if (config.video_max_height > 0) {
		args.push_back("-vf");
		args.push_back(vformat("scale=-2:min(ih\\,%d)", config.video_max_height));
	}
	args.push_back(output_path);
	String output_log;
	int exit_code = -1;
	const Error err = OS::get_singleton()->execute(executable, args, &output_log, &exit_code, true);
	Vector<uint8_t> output = FileAccess::get_file_as_bytes(output_path);
	DirAccess::remove_absolute(input_path);
	DirAccess::remove_absolute(output_path);
	if (err != OK || exit_code != 0 || output.size() < 4 || output[0] != 'O' || output[1] != 'g' || output[2] != 'g' || output[3] != 'S' || output.size() >= r_data.size()) {
		return OK;
	}
	_record_transformed(video_stats, r_data.size(), output.size());
	r_data = output;
	return OK;
}

void WebAssetCompressor::reset_stats() {
	stats = Stats();
	image_stats = CategoryStats();
	model_stats = CategoryStats();
	video_stats = CategoryStats();
	audio_stats = CategoryStats();
	sidecar_stats = CategoryStats();
	warnings.clear();
	ffmpeg_checked = false;
	ffmpeg_available = false;
	ffmpeg_version = String();
	ffmpeg_warning_emitted = false;
}

Error WebAssetCompressor::transform_export_file(const String &p_path, const String &p_type, const HashSet<String> &p_features, Vector<uint8_t> &r_data) {
	if (config.preset == PRESET_DISABLED || _is_internal_metadata(p_path)) {
		_record_skipped(model_stats);
		return OK;
	}

	const uint64_t original_size = r_data.size();
	const String extension = p_path.get_extension().to_lower();
	if (extension == "ogv" && config.video_mode == VIDEO_THEORA_FFMPEG) {
		_check_ffmpeg();
	}
	const String key = _cache_key(p_path, p_type, p_features, r_data);
	Vector<uint8_t> cached_data;
	if (_load_cached(key, original_size, cached_data)) {
		r_data = cached_data;
		CategoryStats *category = &model_stats;
		if (extension == "ctex") {
			category = &image_stats;
		} else if (extension == "ogv") {
			category = &video_stats;
		} else if (extension == "sample") {
			category = &audio_stats;
		}
		category->cached++;
		category->original_bytes += original_size;
		category->compressed_bytes += uint64_t(r_data.size());
		stats.original_bytes += original_size;
		stats.compressed_bytes += uint64_t(r_data.size());
		return OK;
	}

	Error err = OK;
	if (extension == "ctex") {
		err = _transform_ctex(p_path, r_data);
	} else if (extension == "ogv") {
		err = _transform_video(p_path, r_data);
	} else if (extension == "sample") {
		err = _transform_audio_resource(p_path, r_data);
		if (err == OK && uint64_t(r_data.size()) == original_size) {
			err = _transform_binary_resource(p_path, r_data);
		}
	} else if (extension == "mesh") {
		err = _transform_mesh_resource(p_path, r_data);
		if (err == OK && uint64_t(r_data.size()) == original_size) {
			err = _transform_binary_resource(p_path, r_data);
		}
	} else {
		err = _transform_binary_resource(p_path, r_data);
	}
	if (err != OK) {
		return err;
	}

	if (uint64_t(r_data.size()) < original_size) {
		_store_cached(key, r_data);
	} else {
		CategoryStats *category = &model_stats;
		if (extension == "ctex") {
			category = &image_stats;
		} else if (extension == "ogv") {
			category = &video_stats;
		} else if (extension == "sample") {
			category = &audio_stats;
		}
		_record_skipped(*category);
	}
	return OK;
}

Error WebAssetCompressor::precompress_file_gzip(const String &p_src_path, uint64_t &r_original_size, uint64_t &r_gzip_size) {
	r_original_size = 0;
	r_gzip_size = 0;
	if (p_src_path.get_extension().to_lower() == "pck") {
		// A whole-file gzip stream is incompatible with byte-range PCK reads.
		return ERR_UNAVAILABLE;
	}
	const Vector<uint8_t> source = FileAccess::get_file_as_bytes(p_src_path);
	if (source.is_empty() && !FileAccess::exists(p_src_path)) {
		return ERR_FILE_NOT_FOUND;
	}
	r_original_size = source.size();
	const int64_t max_size = Compression::get_max_compressed_buffer_size(source.size(), Compression::MODE_GZIP);
	if (max_size < 0 || max_size > INT32_MAX) {
		return ERR_OUT_OF_MEMORY;
	}
	Vector<uint8_t> compressed;
	compressed.resize(int(max_size));
	const int64_t compressed_size = Compression::compress(compressed.ptrw(), source.ptr(), source.size(), Compression::MODE_GZIP);
	if (compressed_size < 0) {
		return ERR_FILE_CANT_WRITE;
	}
	compressed.resize(int(compressed_size));
	if (compressed.size() >= source.size()) {
		return ERR_UNAVAILABLE;
	}
	Ref<FileAccess> output = FileAccess::open(p_src_path + ".gz", FileAccess::WRITE);
	ERR_FAIL_COND_V(output.is_null(), ERR_CANT_CREATE);
	output->store_buffer(compressed.ptr(), compressed.size());
	r_gzip_size = compressed.size();
	sidecar_stats.transformed++;
	sidecar_stats.original_bytes += r_original_size;
	sidecar_stats.compressed_bytes += r_gzip_size;
	stats.transformed++;
	stats.original_bytes += r_original_size;
	stats.compressed_bytes += r_gzip_size;
	return OK;
}

String WebAssetCompressor::get_summary() const {
	return vformat("Web asset compression:\n  images: %d transformed, %d cached, %d skipped, %d -> %d bytes\n  models/resources: %d transformed, %d cached, %d skipped, %d -> %d bytes\n  video: %d transformed, %d cached, %d skipped, %d -> %d bytes\n  audio: %d transformed, %d cached, %d skipped, %d -> %d bytes\n  sidecars: %d transformed, %d cached, %d skipped, %d -> %d bytes\n  total: %d transformed, %d cached, %d skipped, %d -> %d bytes.",
			image_stats.transformed, image_stats.cached, image_stats.skipped, image_stats.original_bytes, image_stats.compressed_bytes,
			model_stats.transformed, model_stats.cached, model_stats.skipped, model_stats.original_bytes, model_stats.compressed_bytes,
			video_stats.transformed, video_stats.cached, video_stats.skipped, video_stats.original_bytes, video_stats.compressed_bytes,
			audio_stats.transformed, audio_stats.cached, audio_stats.skipped, audio_stats.original_bytes, audio_stats.compressed_bytes,
			sidecar_stats.transformed, sidecar_stats.cached, sidecar_stats.skipped, sidecar_stats.original_bytes, sidecar_stats.compressed_bytes,
			stats.transformed, stats.cached, stats.skipped, stats.original_bytes, stats.compressed_bytes);
}
