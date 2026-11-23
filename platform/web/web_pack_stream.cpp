#include "web_pack_stream.h"

#include "godot_js.h"

#include "core/io/file_access_pack.h"
#include "core/io/resource.h"
#include "core/object/callable_mp.h"
#include "core/object/worker_thread_pool.h"
#include "core/os/mutex.h"
#include "core/os/os.h"
#include "core/os/thread.h"
#include "drivers/unix/file_access_unix.h"
#include "core/io/image.h"

#ifdef WEBGPU_ENABLED
#include "drivers/webgpu/webgpu_perf_stats.h"
#endif

#include <atomic>
#include <cstring>
#include <deque>
#include <unordered_map>

namespace WebPackStream {
namespace {

String pack_path;
uint64_t pack_size = 0;
Mutex state_mutex;

struct StreamFile {
	PartialFile partial;
	Vector<uint8_t> head;
	Vector<uint8_t> tail;
};

// These bytes are copied while the pack is mounted on the browser owner thread.
// After that point worker-side FileAccess instances only read immutable snapshots.
std::unordered_map<int, StreamFile> stream_files;

class FileAccessWebStream final : public FileAccessUnix {
	GDSOFTCLASS(FileAccessWebStream, FileAccessUnix);

	String path;
	uint64_t offset = 0;
	uint64_t length = 0;
	mutable uint64_t position = 0;
	mutable Error error = OK;
	PartialFile partial;
	Vector<uint8_t> head;
	Vector<uint8_t> tail;

public:
	FileAccessWebStream() = default;
	FileAccessWebStream(const String &p_path, const StreamFile &p_file) :
			path(p_path), offset(p_file.partial.offset), length(p_file.partial.size), partial(p_file.partial), head(p_file.head), tail(p_file.tail) {}

	PartialFile get_partial_file() const { return partial; }

	Error open_internal(const String &p_path, int p_flags) override {
		close();
		String current_pack_path;
		uint64_t current_pack_size = 0;
		{
			MutexLock lock(state_mutex);
			current_pack_path = pack_path;
			current_pack_size = pack_size;
		}
		if (p_path != current_pack_path) {
			return FileAccessUnix::open_internal(p_path, p_flags);
		}
		ERR_FAIL_COND_V(p_flags & WRITE, ERR_UNAVAILABLE);
		path = p_path;
		length = current_pack_size;
		return OK;
	}

	void close() override {
		if (path.is_empty()) {
			FileAccessUnix::close();
		} else {
			path.clear();
			offset = length = position = 0;
			error = OK;
			partial = {};
			head.clear();
			tail.clear();
		}
	}

	bool is_open() const override { return !path.is_empty() || FileAccessUnix::is_open(); }
	String get_path() const override { return path.is_empty() ? FileAccessUnix::get_path() : path; }
	String get_path_absolute() const override { return path.is_empty() ? FileAccessUnix::get_path_absolute() : path; }
	bool file_exists(const String &p_path) override {
		MutexLock lock(state_mutex);
		return p_path == pack_path || FileAccessUnix::file_exists(p_path);
	}
	int64_t _get_size(const String &p_path) override {
		MutexLock lock(state_mutex);
		return p_path == pack_path ? int64_t(pack_size) : FileAccessUnix::_get_size(p_path);
	}
	bool _get_read_only_attribute(const String &p_path) override {
		MutexLock lock(state_mutex);
		return p_path == pack_path || FileAccessUnix::_get_read_only_attribute(p_path);
	}

	void seek(uint64_t p_position) override {
		if (path.is_empty()) {
			FileAccessUnix::seek(p_position);
		} else {
			position = p_position;
			error = position > length ? ERR_FILE_EOF : OK;
		}
	}

	void seek_end(int64_t p_position) override {
		if (path.is_empty()) {
			FileAccessUnix::seek_end(p_position);
		} else {
			seek(p_position < -int64_t(length) ? 0 : length + p_position);
		}
	}

	uint64_t get_position() const override { return path.is_empty() ? FileAccessUnix::get_position() : position; }
	uint64_t get_length() const override { return path.is_empty() ? FileAccessUnix::get_length() : length; }
	bool eof_reached() const override { return path.is_empty() ? FileAccessUnix::eof_reached() : error == ERR_FILE_EOF; }
	Error get_error() const override { return path.is_empty() ? FileAccessUnix::get_error() : error; }

	uint64_t get_buffer(uint8_t *p_dst, uint64_t p_length) const override {
		if (path.is_empty()) {
			return FileAccessUnix::get_buffer(p_dst, p_length);
		}

		if (!partial) {
			const uint64_t readable = position < length ? MIN(p_length, length - position) : 0;
			ERR_FAIL_COND_V(readable > UINT32_MAX, 0);
			if (readable && !godot_js_pck_read(double(offset + position), p_dst, uint32_t(readable))) {
				error = ERR_UNAVAILABLE;
				ERR_FAIL_V_MSG(0, vformat("Web pack bytes are not resident for '%s' at offset %d.", path, position));
			}
			position += readable;
			error = readable < p_length ? ERR_FILE_EOF : OK;
			return readable;
		}

		if (position >= length) {
			error = ERR_FILE_EOF;
			return 0;
		}

		const uint8_t *source = nullptr;
		uint64_t source_position = 0;
		uint64_t readable = 0;
		if (position < partial.head_end && position < head.size()) {
			source = head.ptr();
			source_position = position;
			readable = MIN(p_length, partial.head_end - position);
			readable = MIN(readable, uint64_t(head.size()) - source_position);
		} else if (position >= partial.tail_start && position < length && position - partial.tail_start < uint64_t(tail.size())) {
			source = tail.ptr();
			source_position = position - partial.tail_start;
			readable = MIN(p_length, length - position);
			readable = MIN(readable, uint64_t(tail.size()) - source_position);
		}

		if (!source || !readable) {
			error = ERR_UNAVAILABLE;
			return 0;
		}
		memcpy(p_dst, source + source_position, readable);
		position += readable;
		error = readable < p_length ? ERR_UNAVAILABLE : OK;
		return readable;
	}

	Error resize(int64_t p_length) override { return path.is_empty() ? FileAccessUnix::resize(p_length) : ERR_UNAVAILABLE; }
	bool store_buffer(const uint8_t *p_src, uint64_t p_length) override {
		ERR_FAIL_COND_V_MSG(!path.is_empty(), false, "Web pack files are read-only.");
		return FileAccessUnix::store_buffer(p_src, p_length);
	}
	void flush() override {
		ERR_FAIL_COND_MSG(!path.is_empty(), "Web pack files are read-only.");
		FileAccessUnix::flush();
	}
};

class PackSourceWebStream final : public PackSource {
public:
	bool try_open_pack(const String &p_path, bool p_replace_files, uint64_t p_offset, const Vector<uint8_t> &) override {
		if (!Thread::is_main_thread()) {
			return false;
		}
		String current_pack_path;
		{
			MutexLock lock(state_mutex);
			current_pack_path = pack_path;
		}
		if (p_path != current_pack_path || p_offset != 0) {
			return false;
		}

		PackedData *packed = PackedData::get_singleton();
		for (int entry = 0;; ++entry) {
			const int path_size = godot_js_pck_entry_path_size(entry);
			if (path_size == 0) {
				break;
			}
			Vector<char> path_utf8;
			ERR_FAIL_COND_V(path_utf8.resize(path_size) != OK, false);
			double ranges[4];
			uint8_t md5[16];
			godot_js_pck_get_entry(entry, path_utf8.ptrw(), path_size, ranges, md5);
			const String path = String::utf8(path_utf8.ptr());
			const uint64_t offset = uint64_t(ranges[0]);
			const uint64_t size = uint64_t(ranges[1]);
			const uint8_t *mounted_md5 = packed->get_file_hash(path);
			// Preserve the result of any higher-priority pack or patch mounted during setup.
			if (!mounted_md5 || packed->get_size(path) != int64_t(size) || packed->has_delta_patches(path) || std::memcmp(mounted_md5, md5, sizeof(md5)) != 0) {
				continue;
			}

			StreamFile stream_file;
			stream_file.partial = { entry, offset, size, uint64_t(ranges[2]), uint64_t(ranges[3]) };
			ERR_FAIL_COND_V(stream_file.partial.head_end > stream_file.partial.tail_start || stream_file.partial.tail_start > stream_file.partial.size, false);
			ERR_FAIL_COND_V(stream_file.partial.head_end > UINT32_MAX || stream_file.partial.size - stream_file.partial.tail_start > UINT32_MAX, false);
			ERR_FAIL_COND_V(stream_file.head.resize(int(stream_file.partial.head_end)) != OK, false);
			ERR_FAIL_COND_V(stream_file.tail.resize(int(stream_file.partial.size - stream_file.partial.tail_start)) != OK, false);
			if (stream_file.partial.head_end && !godot_js_pck_read(double(offset), stream_file.head.ptrw(), uint32_t(stream_file.partial.head_end))) {
				ERR_FAIL_V_MSG(false, vformat("Failed to snapshot the streamed pack header for '%s'.", path));
			}
			if (!stream_file.tail.is_empty() && !godot_js_pck_read(double(offset + stream_file.partial.tail_start), stream_file.tail.ptrw(), uint32_t(stream_file.tail.size()))) {
				ERR_FAIL_V_MSG(false, vformat("Failed to snapshot the streamed pack tail for '%s'.", path));
			}

			{
				MutexLock lock(state_mutex);
				stream_files[entry] = stream_file;
			}
			packed->add_path(p_path, path, offset, size, md5, this, p_replace_files);
		}
		return true;
	}

	Ref<FileAccess> get_file(const String &p_path, PackedData::PackedFile *p_file, const Vector<uint8_t> &) override {
		ERR_FAIL_COND_V_MSG(PackedData::get_singleton()->has_delta_patches(p_path), Ref<FileAccess>(),
				vformat("Runtime delta patches require fully resident texture bytes for '%s'. Disable progressiveTextureMips.", p_path));
		StreamFile stream_file;
		{
			MutexLock lock(state_mutex);
			for (const auto &entry : stream_files) {
				if (entry.second.partial.offset == p_file->offset) {
					stream_file = entry.second;
					break;
				}
			}
		}
		return memnew(FileAccessWebStream(p_path, stream_file));
	}
};

struct PendingUpgrade {
	ObjectID id;
	String path;
	PartialFile partial;
	Upgrade upgrade;
	uint64_t generation = 0;
};

struct EntryState {
	std::deque<PendingUpgrade> pending;
	Vector<uint8_t> bytes;
	uint32_t inflight = 0;
	bool ready = false;
	bool success = false;
};

struct ReadyUpgrade {
	ObjectID id;
	String path;
	Upgrade upgrade;
	Ref<Image> image;
	int entry = -1;
	uint64_t generation = 0;
	uint64_t bytes = 0;
};

struct DecodeJob {
	PendingUpgrade upgrade;
	Vector<uint8_t> bytes;
};

std::deque<PendingUpgrade> pending_registrations;
std::deque<ReadyUpgrade> ready_upgrades;
std::unordered_map<uint64_t, uint64_t> active_generations;
std::unordered_map<int, EntryState> entries;
std::atomic<uint64_t> next_generation{ 1 };

bool is_generation_current(ObjectID p_id, uint64_t p_generation) {
	MutexLock lock(state_mutex);
	const auto it = active_generations.find(uint64_t(p_id));
	return it != active_generations.end() && it->second == p_generation;
}

void forget_generation(ObjectID p_id, uint64_t p_generation) {
	MutexLock lock(state_mutex);
	const auto it = active_generations.find(uint64_t(p_id));
	if (it != active_generations.end() && it->second == p_generation) {
		active_generations.erase(it);
	}
}

void queue_ready(PendingUpgrade &&p_upgrade, Ref<Image> p_image, uint64_t p_bytes) {
	ReadyUpgrade ready;
	ready.id = p_upgrade.id;
	ready.path = p_upgrade.path;
	ready.upgrade = p_upgrade.upgrade;
	ready.image = p_image;
	ready.entry = p_upgrade.partial.entry;
	ready.generation = p_upgrade.generation;
	ready.bytes = p_bytes;
	MutexLock lock(state_mutex);
	ready_upgrades.push_back(std::move(ready));
}

void decode_upgrade_job(void *p_userdata) {
	DecodeJob *job = static_cast<DecodeJob *>(p_userdata);
	Ref<Image> image;
	if (job->upgrade.upgrade.decode) {
		image = job->upgrade.upgrade.decode(job->bytes, job->upgrade.path);
	}
	queue_ready(std::move(job->upgrade), image, job->bytes.size());
	memdelete(job);
}

void dispatch_decode(PendingUpgrade p_upgrade, const Vector<uint8_t> &p_bytes) {
#ifdef THREADS_ENABLED
	WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
	if (pool && pool->get_thread_count() > 0) {
		DecodeJob *job = memnew(DecodeJob);
		job->upgrade = std::move(p_upgrade);
		job->bytes = p_bytes;
		const WorkerThreadPool::TaskID task = pool->add_native_task(&decode_upgrade_job, job, false, SNAME("Web streamed texture decode"));
		if (task != WorkerThreadPool::INVALID_TASK_ID) {
			return;
		}
		memdelete(job);
	}
#endif

	Ref<Image> image;
	if (p_upgrade.upgrade.decode) {
		image = p_upgrade.upgrade.decode(p_bytes, p_upgrade.path);
	}
	queue_ready(std::move(p_upgrade), image, p_bytes.size());
}

Vector<uint8_t> copy_entry_bytes(int p_entry) {
	ERR_FAIL_COND_V(!Thread::is_main_thread(), Vector<uint8_t>());
	StreamFile stream_file;
	{
		MutexLock lock(state_mutex);
		const auto it = stream_files.find(p_entry);
		if (it == stream_files.end()) {
			return Vector<uint8_t>();
		}
		stream_file = it->second;
	}

	const PartialFile &partial = stream_file.partial;
	ERR_FAIL_COND_V(!partial || partial.size > uint32_t(INT32_MAX) || partial.head_end > partial.tail_start || partial.tail_start > partial.size, Vector<uint8_t>());
	Vector<uint8_t> bytes;
	ERR_FAIL_COND_V(bytes.resize(int(partial.size)) != OK, Vector<uint8_t>());
	if (!stream_file.head.is_empty()) {
		memcpy(bytes.ptrw(), stream_file.head.ptr(), stream_file.head.size());
	}
	const uint64_t middle_size = partial.tail_start - partial.head_end;
	ERR_FAIL_COND_V(middle_size > UINT32_MAX, Vector<uint8_t>());
	if (middle_size && !godot_js_pck_read(double(partial.offset + partial.head_end), bytes.ptrw() + partial.head_end, uint32_t(middle_size))) {
		return Vector<uint8_t>();
	}
	if (!stream_file.tail.is_empty()) {
		memcpy(bytes.ptrw() + partial.tail_start, stream_file.tail.ptr(), stream_file.tail.size());
	}
	return bytes;
}

void cancel_upgrade(int p_entry, uint64_t p_id, uint64_t p_generation) {
	const auto entry_it = entries.find(p_entry);
	if (entry_it != entries.end()) {
		std::deque<PendingUpgrade> &pending = entry_it->second.pending;
		for (auto it = pending.begin(); it != pending.end(); ++it) {
			if (uint64_t(it->id) == p_id && it->generation == p_generation) {
				pending.erase(it);
				break;
			}
		}
	}
	forget_generation(ObjectID(p_id), p_generation);
}

Callable upgrade_cancellation(int p_entry, ObjectID p_id, uint64_t p_generation) {
	return callable_mp_static(&cancel_upgrade).bind(p_entry, int64_t(uint64_t(p_id)), int64_t(p_generation));
}

void disconnect_upgrade(const PendingUpgrade &p_upgrade) {
	if (Object *object = ObjectDB::get_instance(p_upgrade.id)) {
		object->disconnect(SNAME("changed"), upgrade_cancellation(p_upgrade.partial.entry, p_upgrade.id, p_upgrade.generation));
	}
}

void finish_entry_if_idle(int p_entry) {
	const auto it = entries.find(p_entry);
	if (it == entries.end() || !it->second.ready || !it->second.pending.empty() || it->second.inflight != 0) {
		return;
	}
	godot_js_pck_evict_middle(p_entry);
	entries.erase(it);
}

void drain_registrations() {
	std::deque<PendingUpgrade> registrations;
	{
		MutexLock lock(state_mutex);
		registrations.swap(pending_registrations);
	}

	while (!registrations.empty()) {
		PendingUpgrade registration = std::move(registrations.front());
		registrations.pop_front();
		const int entry = registration.partial.entry;
		Ref<Resource> resource(Object::cast_to<Resource>(ObjectDB::get_instance(registration.id)));
		if (resource.is_null()) {
			forget_generation(registration.id, registration.generation);
			continue;
		}

		EntryState &state = entries[entry];
		if (state.ready && !state.success) {
			forget_generation(registration.id, registration.generation);
			continue;
		}
		const Error error = resource->connect(SNAME("changed"), upgrade_cancellation(entry, registration.id, registration.generation), Object::CONNECT_ONE_SHOT);
		if (error != OK) {
			forget_generation(registration.id, registration.generation);
			continue;
		}

		const bool request = !state.ready && state.pending.empty();
		state.pending.push_back(std::move(registration));
		if (state.ready) {
			while (!state.pending.empty()) {
				PendingUpgrade upgrade = std::move(state.pending.front());
				state.pending.pop_front();
				state.inflight++;
				dispatch_decode(std::move(upgrade), state.bytes);
			}
		}
		if (request) {
			// This is the only place registrations initiate a network request, and it is main-thread-only.
			godot_js_pck_request_full(entry);
		}
	}
}

void drop_pending(int p_entry) {
	const auto it = entries.find(p_entry);
	if (it == entries.end()) {
		return;
	}
	while (!it->second.pending.empty()) {
		PendingUpgrade upgrade = std::move(it->second.pending.front());
		it->second.pending.pop_front();
		disconnect_upgrade(upgrade);
		forget_generation(upgrade.id, upgrade.generation);
	}
}

} // namespace

void initialize() {
	ERR_FAIL_COND_MSG(!Thread::is_main_thread(), "WebPackStream must be initialized on the browser owner thread.");
	const uint64_t initialized_pack_size = uint64_t(godot_js_pck_get_size());
	String initialized_pack_path;
	if (initialized_pack_size > 0) {
		const int path_size = godot_js_pck_path_size();
		Vector<char> path_utf8;
		ERR_FAIL_COND(path_utf8.resize(path_size) != OK);
		godot_js_pck_get_path(path_utf8.ptrw(), path_size);
		initialized_pack_path = String::utf8(path_utf8.ptr());
	}
	{
		MutexLock lock(state_mutex);
		pack_size = initialized_pack_size;
		pack_path = initialized_pack_path;
		stream_files.clear();
	}
	if (initialized_pack_size > 0) {
		FileAccess::make_default<FileAccessWebStream>(FileAccess::ACCESS_FILESYSTEM);
	}
}

void mount_partial_files() {
	ERR_FAIL_COND_MSG(!Thread::is_main_thread(), "WebPackStream partial files must be mounted on the browser owner thread.");
	if (godot_js_pck_entry_path_size(0) > 0) {
		// Main::setup has created PackedData and the native parser has mounted the base pack.
		PackSourceWebStream *source = memnew(PackSourceWebStream);
		PackedData::get_singleton()->add_pack_source(source);
		String current_pack_path;
		{
			MutexLock lock(state_mutex);
			current_pack_path = pack_path;
		}
		source->try_open_pack(current_pack_path, true, 0, {});
	}
}

PartialFile query_partial(const Ref<FileAccess> &p_file) {
	if (const auto *stream = Object::cast_to<FileAccessWebStream>(p_file.ptr())) {
		return stream->get_partial_file();
	}
	return {};
}

void register_texture_upgrade(PartialFile p_file, const String &p_path, Resource &r_texture, Upgrade p_upgrade) {
	if (!p_file || !p_upgrade.decode || !p_upgrade.apply) {
		return;
	}
	PendingUpgrade registration;
	registration.id = r_texture.get_instance_id();
	registration.path = p_path;
	registration.partial = p_file;
	registration.upgrade = p_upgrade;
	registration.generation = next_generation.fetch_add(1, std::memory_order_relaxed);
	{
		MutexLock lock(state_mutex);
		if (active_generations.find(uint64_t(registration.id)) != active_generations.end()) {
			return; // Coalesce reentrant loads and duplicate registrations for this resource.
		}
		active_generations[uint64_t(registration.id)] = registration.generation;
		pending_registrations.push_back(std::move(registration));
	}
}

void poll_upgrades(uint64_t p_budget_usec) {
	ERR_FAIL_COND_MSG(!Thread::is_main_thread(), "WebPackStream upgrades must be polled on the browser owner thread.");
	drain_registrations();

	while (true) {
		int success = 0;
		const int entry = godot_js_pck_poll_ready(&success);
		if (entry < 0) {
			break;
		}
		auto it = entries.find(entry);
		if (it == entries.end()) {
			godot_js_pck_evict_middle(entry);
			continue;
		}
		EntryState &state = it->second;
		state.ready = true;
		state.success = success != 0;
		if (state.success) {
			state.bytes = copy_entry_bytes(entry);
			state.success = !state.bytes.is_empty();
		}
		if (!state.success) {
			drop_pending(entry);
			finish_entry_if_idle(entry);
			continue;
		}
		while (!state.pending.empty()) {
			PendingUpgrade upgrade = std::move(state.pending.front());
			state.pending.pop_front();
			state.inflight++;
			dispatch_decode(std::move(upgrade), state.bytes);
		}
	}

	const uint64_t start = OS::get_singleton()->get_ticks_usec();
	while (true) {
		if (OS::get_singleton()->get_ticks_usec() - start >= p_budget_usec) {
			break;
		}
		ReadyUpgrade ready;
		{
			MutexLock lock(state_mutex);
			if (ready_upgrades.empty()) {
				break;
			}
			ready = std::move(ready_upgrades.front());
			ready_upgrades.pop_front();
		}

		const bool current = is_generation_current(ready.id, ready.generation);
		Ref<Resource> resource;
		if (current) {
			resource = Ref<Resource>(Object::cast_to<Resource>(ObjectDB::get_instance(ready.id)));
		}
		if (resource.is_valid() && ready.image.is_valid() && ready.upgrade.apply) {
			resource->disconnect(SNAME("changed"), upgrade_cancellation(ready.entry, ready.id, ready.generation));
			ready.upgrade.apply(ready.path, **resource, ready.image);
			forget_generation(ready.id, ready.generation);
#ifdef WEBGPU_ENABLED
			if (godot::webgpu::webgpu_perf_is_enabled()) {
				godot::webgpu::webgpu_perf_stats.frame.work.upgrade_count++;
				godot::webgpu::webgpu_perf_stats.frame.work.upgrade_bytes += ready.bytes;
			}
#endif
		} else {
			if (resource.is_valid()) {
				resource->disconnect(SNAME("changed"), upgrade_cancellation(ready.entry, ready.id, ready.generation));
			}
			forget_generation(ready.id, ready.generation);
		}

		auto entry_it = entries.find(ready.entry);
		if (entry_it != entries.end() && entry_it->second.inflight > 0) {
			entry_it->second.inflight--;
		}
		finish_entry_if_idle(ready.entry);
	}
}

void clear_upgrades() {
	ERR_FAIL_COND_MSG(!Thread::is_main_thread(), "WebPackStream upgrades must be cleared on the browser owner thread.");
	for (auto &entry : entries) {
		drop_pending(entry.first);
	}
	entries.clear();
	{
		MutexLock lock(state_mutex);
		pending_registrations.clear();
		ready_upgrades.clear();
		active_generations.clear();
	}
}

} // namespace WebPackStream
