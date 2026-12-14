/**************************************************************************/
/*  library_godot_shader_cache.js                                         */
/**************************************************************************/

const GodotWebGPUShaderCacheLib = {
	$GodotWebGPUShaderCache__deps: ['$stringToUTF8', '$lengthBytesUTF8', '$UTF8ToString'],
	$GodotWebGPUShaderCache: {
		MAX_PENDING_ENTRIES: 4096,
		MAX_PENDING_BYTES: 64 * 1024 * 1024,
		db: null,
		dbPromise: null,
		pending: [],
		pendingBytes: 0,
		flushScheduled: false,
		prunedPrefix: null,

		open: function () {
			if (GodotWebGPUShaderCache.db) {
				return Promise.resolve(GodotWebGPUShaderCache.db);
			}
			if (GodotWebGPUShaderCache.dbPromise) {
				return GodotWebGPUShaderCache.dbPromise;
			}
			if (typeof indexedDB === 'undefined') {
				return Promise.resolve(null);
			}
			GodotWebGPUShaderCache.dbPromise = new Promise(function (resolve) {
				var request;
				try {
					request = indexedDB.open('godot_webgpu_shader_cache_v1', 1);
				} catch (error) {
					console.warn('Godot WebGPU shader cache is unavailable:', error);
					resolve(null);
					return;
				}
				request.onupgradeneeded = function (event) {
					var db = event.target.result;
					if (!db.objectStoreNames.contains('plans')) {
						db.createObjectStore('plans');
					}
				};
				request.onsuccess = function (event) {
					GodotWebGPUShaderCache.db = event.target.result;
					GodotWebGPUShaderCache.db.onversionchange = function () {
						GodotWebGPUShaderCache.db.close();
						GodotWebGPUShaderCache.db = null;
					};
					resolve(GodotWebGPUShaderCache.db);
				};
				request.onerror = function () {
					resolve(null);
				};
				request.onblocked = function () {
					resolve(null);
				};
			});
			return GodotWebGPUShaderCache.dbPromise;
		},

		scheduleFlush: function () {
			if (GodotWebGPUShaderCache.flushScheduled) {
				return;
			}
			GodotWebGPUShaderCache.flushScheduled = true;
			setTimeout(function () {
				GodotWebGPUShaderCache.flushScheduled = false;
				GodotWebGPUShaderCache.flush();
			}, 0);
		},

		flush: function () {
			if (GodotWebGPUShaderCache.pending.length === 0) {
				return;
			}
			var batch = GodotWebGPUShaderCache.pending;
			GodotWebGPUShaderCache.pending = [];
			GodotWebGPUShaderCache.pendingBytes = 0;
			GodotWebGPUShaderCache.open().then(function (db) {
				if (!db) {
					return;
				}
				var transaction;
				try {
					transaction = db.transaction(['plans'], 'readwrite');
					var store = transaction.objectStore('plans');
					var activePrefix = null;
					for (var i = 0; i < batch.length; i++) {
						if (!activePrefix && typeof batch[i].key === 'string') {
							var stagesIdx = batch[i].key.indexOf(';stages=');
							if (stagesIdx > 0) {
								activePrefix = batch[i].key.slice(0, stagesIdx + 8);
							}
						}
						store.put(batch[i].data, batch[i].key);
					}
					if (activePrefix && GodotWebGPUShaderCache.prunedPrefix !== activePrefix) {
						GodotWebGPUShaderCache.prunedPrefix = activePrefix;
						var cursorReq = store.openKeyCursor();
						cursorReq.onsuccess = function (ev) {
							var cursor = ev.target.result;
							if (!cursor) {
								return;
							}
							if (typeof cursor.key === 'string' && cursor.key.indexOf(activePrefix) !== 0) {
								store.delete(cursor.key);
							}
							cursor.continue();
						};
					}
				} catch (error) {
					console.warn('Godot WebGPU shader cache write failed:', error);
				}
			}).catch(function (error) {
				console.warn('Godot WebGPU shader cache write failed:', error);
				GodotWebGPUShaderCache.db = null;
				GodotWebGPUShaderCache.dbPromise = null;
			});
		},

		takeCount: function () {
			var entries = Module['webgpuShaderCachePreload'];
			return Array.isArray(entries) ? Math.min(entries.length, 4096) : 0;
		},

		takeEntry: function (index, keyPtr, keyCapacity, dataPtr, dataCapacity, sizesPtr) {
			var entries = Module['webgpuShaderCachePreload'];
			if (!Array.isArray(entries) || index < 0 || index >= entries.length) {
				return 0;
			}
			var entry = entries[index];
			if (!entry || typeof entry.key !== 'string') {
				return 0;
			}
			var keyBytes = lengthBytesUTF8(entry.key);
			var data = entry.data instanceof Uint8Array ? entry.data : new Uint8Array(entry.data || 0);
			if (keyBytes + 1 > keyCapacity || data.byteLength > dataCapacity) {
				return 0;
			}
			stringToUTF8(entry.key, keyPtr, keyCapacity);
			HEAPU8.set(data, dataPtr >>> 0);
			HEAPU32[sizesPtr >>> 2] = keyBytes;
			HEAPU32[(sizesPtr >>> 2) + 1] = data.byteLength;
			if (index + 1 >= Math.min(entries.length, 4096)) {
				Module['webgpuShaderCachePreload'] = [];
			}
			return 1;
		},

		put: function (keyPtr, dataPtr, size) {
			if (!keyPtr || !dataPtr || size <= 0 || size > 512 * 1024) {
				return;
			}
			var key = UTF8ToString(keyPtr);
			if (!key || key.length > 8192) {
				return;
			}
			// Copy into a non-shared ArrayBuffer so IndexedDB structured cloning succeeds under SharedArrayBuffer/threads=yes.
			var data = new Uint8Array(size);
			data.set(HEAPU8.subarray(dataPtr >>> 0, (dataPtr >>> 0) + size));
			while (GodotWebGPUShaderCache.pending.length >= GodotWebGPUShaderCache.MAX_PENDING_ENTRIES || GodotWebGPUShaderCache.pendingBytes + data.byteLength > GodotWebGPUShaderCache.MAX_PENDING_BYTES) {
				if (GodotWebGPUShaderCache.pending.length === 0) {
					return;
				}
				GodotWebGPUShaderCache.pendingBytes -= GodotWebGPUShaderCache.pending.shift().data.byteLength;
			}
			GodotWebGPUShaderCache.pending.push({ key: key, data: data });
			GodotWebGPUShaderCache.pendingBytes += data.byteLength;
			GodotWebGPUShaderCache.scheduleFlush();
		},
	},

	godot_js_shader_cache_take_count__proxy: 'sync',
	godot_js_shader_cache_take_count__sig: 'i',
	godot_js_shader_cache_take_count: function () {
		return GodotWebGPUShaderCache.takeCount();
	},

	godot_js_shader_cache_take_entry__proxy: 'sync',
	godot_js_shader_cache_take_entry__sig: 'iiiiiii',
	godot_js_shader_cache_take_entry: function (index, keyPtr, keyCapacity, dataPtr, dataCapacity, sizesPtr) {
		return GodotWebGPUShaderCache.takeEntry(index, keyPtr, keyCapacity, dataPtr, dataCapacity, sizesPtr);
	},

	godot_js_shader_cache_put__proxy: 'sync',
	godot_js_shader_cache_put__sig: 'viii',
	godot_js_shader_cache_put: function (keyPtr, dataPtr, size) {
		GodotWebGPUShaderCache.put(keyPtr, dataPtr, size);
	},
};

autoAddDeps(GodotWebGPUShaderCacheLib, '$GodotWebGPUShaderCache');
mergeInto(LibraryManager.library, GodotWebGPUShaderCacheLib);
