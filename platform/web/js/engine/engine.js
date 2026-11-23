/**
 * Projects exported for the Web expose the :js:class:`Engine` class to the JavaScript environment, that allows
 * fine control over the engine's start-up process.
 *
 * This API is built in an asynchronous manner and requires basic understanding
 * of `Promises <https://developer.mozilla.org/en-US/docs/Web/JavaScript/Guide/Using_promises>`__.
 *
 * @module Engine
 * @header Web export JavaScript reference
 */
const Engine = (function () {
	const preloader = new Preloader();

	let loadPromise = null;
	let loadPath = '';
	let initPromise = null;

	// Keep these ranges within the phase ceilings used by the default HTML shell.
	// Native stage keys come from web_main.cpp through godot_js_os_report_progress.
	const nativeStartupStages = {
		'setup2_display': ['engine', 0.55, 0.59, 'Initializing servers and display...'],
		'setup2_rendering': ['engine', 0.59, 0.64, 'Initializing renderer and shaders...'],
		'setup2_audio_and_window': ['engine', 0.64, 0.67, 'Initializing audio and window settings...'],
		'setup2_text': ['engine', 0.67, 0.69, 'Initializing text and translations...'],
		'setup2_scene': ['engine', 0.69, 0.72, 'Registering scene types and modules...'],
		'setup2_finalize': ['engine', 0.72, 0.74, 'Initializing scripts and server singletons...'],
		'start_prep': ['scene', 0.74, 0.77, 'Preparing the scene tree and autoloads...'],
		'scene_load': ['scene', 0.77, 0.89, 'Loading scene and resident textures...'],
		'start_finish': ['scene', 0.89, 0.89, 'Finishing scene startup...'],
		'shader_prewarm': ['pipelines', 0.89, 0.95, 'Preparing shader plans...'],
		'first_frame': ['pipelines', 0.95, 0.985, 'Preparing first frame pipelines...'],
		'running': ['ready', 1, 1, 'Ready'],
	};
	const startupPhaseIndexes = {
		'wasm': 1,
		'wasm_init': 1,
		'pack_stream': 2,
		'pack': 2,
		'renderer': 3,
		'engine': 4,
		'scene': 5,
		'pipelines': 6,
		'ready': 6,
	};
	const shaderCacheMaxEntries = 2048;
	const shaderCacheMaxBytes = 64 * 1024 * 1024;

	function preloadWebGPUShaderCache() {
		if (typeof indexedDB === 'undefined') {
			return Promise.resolve([]);
		}
		return new Promise(function (resolve) {
			let request;
			try {
				request = indexedDB.open('godot_webgpu_shader_cache_v1', 1);
			} catch (error) {
				resolve([]);
				return;
			}
			let settled = false;
			const entries = [];
			let totalBytes = 0;
			let timeoutId = null;
			const finish = function () {
				if (!settled) {
					settled = true;
					clearTimeout(timeoutId);
					resolve(entries);
				}
			};
			timeoutId = setTimeout(finish, 1000);
			request.onupgradeneeded = function (event) {
				const db = event.target.result;
				if (!db.objectStoreNames.contains('plans')) {
					db.createObjectStore('plans');
				}
			};
			request.onerror = finish;
			request.onblocked = finish;
			request.onsuccess = function (event) {
				const db = event.target.result;
				try {
					const transaction = db.transaction(['plans'], 'readonly');
					const cursorRequest = transaction.objectStore('plans').openCursor();
					cursorRequest.onerror = finish;
					cursorRequest.onsuccess = function (cursorEvent) {
						const cursor = cursorEvent.target.result;
						if (!cursor || entries.length >= shaderCacheMaxEntries || totalBytes >= shaderCacheMaxBytes) {
							finish();
							return;
						}
						const value = cursor.value;
						const data = value instanceof Uint8Array ? new Uint8Array(value) : new Uint8Array(value || 0);
						if (typeof cursor.key === 'string' && data.byteLength <= 512 * 1024 && totalBytes + data.byteLength <= shaderCacheMaxBytes) {
							entries.push({ 'key': cursor.key, 'data': data });
							totalBytes += data.byteLength;
						}
						cursor.continue();
					};
				} catch (error) {
					finish();
				}
			};
		});
	}

	/**
	 * @classdesc The ``Engine`` class provides methods for loading and starting exported projects on the Web. For default export
	 * settings, this is already part of the exported HTML page. To understand practical use of the ``Engine`` class,
	 * see :ref:`Custom HTML page for Web export <doc_customizing_html5_shell>`.
	 *
	 * @description Create a new Engine instance with the given configuration.
	 *
	 * @global
	 * @constructor
	 * @param {EngineConfig} initConfig The initial config for this instance.
	 */
	function Engine(initConfig) { // eslint-disable-line no-shadow
		this.config = new InternalConfig(initConfig);
		this.rtenv = null;
		this.renderingBackend = null;
		this.packStream = null;
		this.progress = 0;
		this.progressLabel = '';
		this.progressPhase = '';
		this.progressBytesLoaded = 0;
		this.progressBytesTotal = 0;
		this.wasmFile = '';
		this.packFile = '';
		this.rejectStartup = null;
		this.webgpuShaderCachePromise = null;
	}

	function inferPhase(ratio, label) {
		const text = (label || '').toLowerCase();
		if (text.includes('ready') || ratio >= 0.999) {
			return 'ready';
		}
		if (text.includes('first frame') || text.includes('pipeline')) {
			return 'pipelines';
		}
		if (text.includes('scene') || text.includes('resident')) {
			return 'scene';
		}
		if (text.includes('shader') || text.includes('initializing renderer')) {
			return 'engine';
		}
		if (text.includes('browser renderer') || text.includes('webgpu')) {
			return 'renderer';
		}
		if (text.includes('stream')) {
			return 'pack_stream';
		}
		if (text.includes('pack') || text.includes('project')) {
			return 'pack';
		}
		return ratio < 0.25 ? 'wasm' : 'engine';
	}

	function reportProgress(engine, ratio, label, phase, bytesLoaded, bytesTotal, nativeStage) {
		const current = Math.max(engine.progress, Math.min(10000, Math.round(ratio * 10000)));
		const resolvedPhase = phase || inferPhase(current / 10000, label);
		const loadedBytes = bytesLoaded || 0;
		const totalBytes = bytesTotal || 0;
		if (!nativeStage && current === engine.progress && label === engine.progressLabel && resolvedPhase === engine.progressPhase
			&& loadedBytes === engine.progressBytesLoaded && totalBytes === engine.progressBytesTotal) {
			return;
		}
		engine.progress = current;
		engine.progressLabel = label;
		engine.progressPhase = resolvedPhase;
		engine.progressBytesLoaded = loadedBytes;
		engine.progressBytesTotal = totalBytes;
		window['godotStartupStatus'] = {
			'stage': nativeStage ? nativeStage.key : resolvedPhase,
			'ratio': current / 10000,
			'label': label,
			'phase': resolvedPhase,
			'phaseIndex': startupPhaseIndexes[resolvedPhase] || 0,
			'phaseCount': 6,
			'detail': nativeStage ? nativeStage.detail : '',
			'stageRatio': nativeStage ? nativeStage.ratio : null,
			'bytesLoaded': loadedBytes,
			'bytesTotal': totalBytes,
		};
		if (typeof engine.config.onProgress === 'function') {
			try {
				engine.config.onProgress(current, 10000);
			} catch (error) {
				console.error('Godot startup progress callback failed:', error);
			}
		}
	}

	function reportNativeStartupProgress(engine, ratio, key) {
		const stage = nativeStartupStages[key];
		if (!stage) {
			// Older engine binaries pass an overall ratio and a user-facing label.
			reportProgress(engine, ratio, key);
			return;
		}
		const [phase, start, end, label] = stage;
		const fraction = Number.isFinite(ratio) ? Math.min(1, Math.max(0, ratio)) : 0;
		const detail = key === 'scene_load' ? `${Math.round(fraction * 100)}%` : label;
		reportProgress(engine, start + (end - start) * fraction, label, phase, 0, 0, { key: key, ratio: fraction, detail: detail });
	}

	/**
	 * Load the engine from the specified base path.
	 *
	 * @param {string} basePath Base path of the engine to load.
	 * @param {number=} [size=0] The file size if known.
	 * @returns {Promise} A Promise that resolves once the engine is loaded.
	 *
	 * @function Engine.load
	 */
	Engine.load = function (basePath, size) {
		if (loadPromise == null) {
			loadPath = basePath;
			loadPromise = preloader.loadPromise(`${loadPath}.wasm`, size, true);
		}
		return loadPromise;
	};

	/**
	 * Unload the engine to free memory.
	 *
	 * This method will be called automatically depending on the configuration. See :js:attr:`unloadAfterInit`.
	 *
	 * @function Engine.unload
	 */
	Engine.unload = function () {
		loadPromise = null;
	};

	/**
	 * Safe Engine constructor, creates a new prototype for every new instance to avoid prototype pollution.
	 * @ignore
	 * @constructor
	 */
	function SafeEngine(initConfig) {
		const proto = /** @lends Engine.prototype */ {
			/**
			 * Initialize the engine instance. Optionally, pass the base path to the engine to load it,
			 * if it hasn't been loaded yet. See :js:meth:`Engine.load`.
			 *
			 * @param {string=} basePath Base path of the engine to load.
			 * @return {Promise} A ``Promise`` that resolves once the engine is loaded and initialized.
			 */
			init: function (basePath) {
				if (initPromise) {
					return initPromise;
				}
				if (loadPromise == null) {
					if (!basePath) {
						initPromise = Promise.reject(new Error('A base path must be provided when calling `init` and the engine is not loaded.'));
						return initPromise;
					}
					Engine.load(basePath, this.config.fileSizes[`${basePath}.wasm`]);
				}
				if (!this.wasmFile && loadPath) {
					this.wasmFile = `${loadPath}.wasm`;
				}
				const me = this;
				function doInit(promise) {
					// Care! Promise chaining is bogus with old emscripten versions.
					// This caused a regression with the Mono build (which uses an older emscripten version).
					// Make sure to test that when refactoring.
					return new Promise(function (resolve, reject) {
						function onFailure(error) {
							reject(error);
							if (me.rejectStartup) {
								me.rejectStartup(error);
							}
						}
						promise.then(function (response) {
							const cloned = new Response(response.clone().body, { 'headers': [['content-type', 'application/wasm']] });
							return Godot(me.config.getModuleConfig(loadPath, cloned, onFailure));
						}).then(function (module) {
							return module['initFS'](me.config.persistentPaths).then(function () {
								me.rtenv = module;
								if (me.config.unloadAfterInit) {
									Engine.unload();
								}
								if (me.progress < 2600) {
									reportProgress(me, 0.26, 'Analyzing project pack index...', 'wasm_init', 0, 0);
								}
								resolve();
							});
						}).catch(onFailure);
					});
				}
				preloader.setProgressFunc(function (loaded, total) {
					// Do not display network progress after initialization stages begin.
					if (me.progress >= 5000) {
						return;
					}
					const wasmStat = me.wasmFile ? preloader.getFileStatus(me.wasmFile) : null;
					const packStat = me.packFile ? preloader.getFileStatus(me.packFile) : null;
					if (wasmStat) {
						if (!wasmStat.done) {
							const wasmRatio = wasmStat.total > 0 ? Math.min(1, wasmStat.loaded / wasmStat.total) : 0;
							reportProgress(me, wasmRatio * 0.24, 'Downloading engine core...', 'wasm', wasmStat.loaded, wasmStat.total);
						} else if (packStat && packStat.total > 0) {
							const packRatio = Math.min(1, packStat.loaded / packStat.total);
							const streamed = !!packStat.streamed;
							reportProgress(me, 0.26 + packRatio * 0.24, streamed ? 'Streaming boot assets...' : 'Downloading project pack...', streamed ? 'pack_stream' : 'pack', packStat.loaded, packStat.total);
						} else {
							reportProgress(me, 0.25, 'Compiling WebAssembly runtime...', 'wasm_init', 0, 0);
						}
						return;
					}
					reportProgress(me, total > 0 ? Math.min(0.4999, 0.5 * loaded / total) : 0, 'Downloading engine and project...', 'pack', loaded, total);
				});
				initPromise = doInit(loadPromise);
				return initPromise;
			},

			/**
			 * Load a file so it is available in the instance's file system once it runs. Must be called **before** starting the
			 * instance.
			 *
			 * If not provided, the ``path`` is derived from the URL of the loaded file.
			 *
			 * @param {string|ArrayBuffer} file The file to preload.
			 *
			 * If a ``string`` the file will be loaded from that path.
			 *
			 * If an ``ArrayBuffer`` or a view on one, the buffer will used as the content of the file.
			 *
			 * @param {string=} path Path by which the file will be accessible. Required, if ``file`` is not a string.
			 *
			 * @returns {Promise} A Promise that resolves once the file is loaded.
			 */
			preloadFile: function (file, path) {
				return preloader.preload(file, path, this.config.fileSizes[file]);
			},

			/**
			 * Start the engine instance using the given override configuration (if any).
			 * :js:meth:`startGame <Engine.prototype.startGame>` can be used in typical cases instead.
			 *
			 * This will initialize the instance if it is not initialized. For manual initialization, see :js:meth:`init <Engine.prototype.init>`.
			 * The engine must be loaded beforehand.
			 *
			 * Fails if a canvas cannot be found on the page, or not specified in the configuration.
			 *
			 * @param {EngineConfig} override An optional configuration override.
			 * @return {Promise} Promise that resolves once the engine started.
			 */
			start: function (override) {
				this.config.update(override);
				const me = this;
				if (!me.webgpuShaderCachePromise) {
					me.webgpuShaderCachePromise = preloadWebGPUShaderCache();
				}
				const shaderCachePromise = me.webgpuShaderCachePromise;
				return me.init().then(async function () {
					if (!me.rtenv) {
						return Promise.reject(new Error('The engine must be initialized before it can be started'));
					}

					reportProgress(me, 0.52, 'Preparing browser renderer...', 'renderer', 0, 0);
					const rendering = await me.config.negotiateRendering(me.rtenv['godotRenderingDrivers']);
					me.renderingBackend = rendering.state;
					window['godotRenderingBackend'] = rendering.state;
					reportProgress(me, 0.54, 'Starting engine runtime...', 'renderer', 0, 0);
					if (rendering.device) {
						me.rtenv['preinitializedWebGPUDevice'] = rendering.device;
						rendering.state['uncapturedErrors'] = [];
						rendering.device['lost'].then(function (info) {
							rendering.state['deviceLost'] = info['message'] || info['reason'] || 'lost';
						});
						if (typeof rendering.device['addEventListener'] === 'function') {
							rendering.device['addEventListener']('uncapturederror', function (event) {
								const err = event && event['error'];
								const msg = (err && err['message']) ? String(err['message']) : String(err);
								if (rendering.state['uncapturedErrors'].length < 32) {
									rendering.state['uncapturedErrors'].push(msg);
								}
								console.error('[Godot WebGPU]', msg);
							});
						}
					}
					// Preload GDExtension libraries.
					if (me.config.gdextensionLibs.length > 0 && !me.rtenv['loadDynamicLibrary']) {
						return Promise.reject(new Error('GDExtension libraries are not supported by this engine version. '
							+ 'Enable "Extensions Support" for your export preset and/or build your custom template with "dlink_enabled=yes".'));
					}
					return new Promise(function (resolve, reject) {
						function rejectStartup(error) {
							me.rejectStartup = null;
							initPromise = null;
							reject(error);
						}
						function startupExit(code, message) {
							if (me.rejectStartup) {
								const error = new Error(message);
								error['exitCode'] = code;
								rejectStartup(error);
							}
						}
						me.rejectStartup = rejectStartup;
						try {
							const config = me.config.getGodotConfig(function (code) {
								me.rtenv = null;
								startupExit(code, `Godot exited before its first frame (status ${code}).`);
							}, function (ratio, stage) {
								reportNativeStartupProgress(me, ratio, stage);
							}, function () {
								if (me.rejectStartup) {
									me.rejectStartup = null;
									initPromise = null;
									resolve();
									me.installServiceWorker().catch(function (error) { console.error(error); });
								}
							}, startupExit);
							me.rtenv['initConfig'](config);
							for (const file of preloader.preloadedFiles) {
								me.rtenv['copyToFS'](file.path, file.buffer, file.owned);
							}
							preloader.preloadedFiles.length = 0;
							if (me.packStream) {
								me.rtenv['initPackStream'](me.packStream);
								me.packStream = null;
							}
							shaderCachePromise.then(function (entries) {
								me.rtenv['webgpuShaderCachePreload'] = entries;
								me.rtenv['callMain'](rendering.args);
							}, rejectStartup);
						} catch (error) {
							rejectStartup(error);
						}
					});
				});
			},

			getRenderingBackend: function () {
				return this.renderingBackend;
			},

			/**
			 * Start the game instance using the given configuration override (if any).
			 *
			 * This will initialize the instance if it is not initialized. For manual initialization, see :js:meth:`init <Engine.prototype.init>`.
			 *
			 * This will load the engine if it is not loaded, and preload the main pck.
			 *
			 * This method expects the initial config (or the override) to have both the :js:attr:`executable` and :js:attr:`mainPack`
			 * properties set (normally done by the editor during export).
			 *
			 * @param {EngineConfig} override An optional configuration override.
			 * @return {Promise} Promise that resolves once the game started.
			 */
			startGame: function (override) {
				this.config.update(override);
				// Add main-pack argument.
				const exe = this.config.executable;
				const pack = this.config.mainPack || `${exe}.pck`;
				this.wasmFile = `${exe}.wasm`;
				this.packFile = pack;
				const me = this;
				me.webgpuShaderCachePromise = preloadWebGPUShaderCache();
				const initialized = this.init(exe);
				const loaded = (async function () {
					if (me.config.streamPack && !me.config.args.includes('--main-pack')) {
						me.packStream = await preloader.loadPack(pack, async function () {
							if (!me.config.progressiveTextureMips) {
								return false;
							}
							await initialized;
							return !me.rtenv['godotThreaded'];
						});
					}
					if (!me.packStream) {
						await me.preloadFile(pack, pack);
					}
				})();
				return Promise.all([initialized, loaded]).then(function () {
					me.config.args = ['--main-pack', pack].concat(me.config.args);
					return me.start.apply(me);
				});
			},

			/**
			 * Create a file at the specified ``path`` with the passed as ``buffer`` in the instance's file system.
			 *
			 * @param {string} path The location where the file will be created.
			 * @param {ArrayBuffer} buffer The content of the file.
			 */
			copyToFS: function (path, buffer) {
				if (this.rtenv == null) {
					throw new Error('Engine must be inited before copying files');
				}
				this.rtenv['copyToFS'](path, buffer);
			},

			/**
			 * Request that the current instance quit.
			 *
			 * This is akin the user pressing the close button in the window manager, and will
			 * have no effect if the engine has crashed, or is stuck in a loop.
			 *
			 */
			requestQuit: function () {
				if (this.rtenv) {
					this.rtenv['request_quit']();
				}
			},

			/**
			 * Install the progressive-web app service worker.
			 * @returns {Promise} The service worker registration promise.
			 */
			installServiceWorker: function () {
				if (this.config.serviceWorker && 'serviceWorker' in navigator) {
					try {
						return navigator.serviceWorker.register(this.config.serviceWorker);
					} catch (e) {
						return Promise.reject(e);
					}
				}
				return Promise.resolve();
			},
		};

		Engine.prototype = proto;
		// Closure compiler exported instance methods.
		Engine.prototype['init'] = Engine.prototype.init;
		Engine.prototype['preloadFile'] = Engine.prototype.preloadFile;
		Engine.prototype['start'] = Engine.prototype.start;
		Engine.prototype['startGame'] = Engine.prototype.startGame;
		Engine.prototype['getRenderingBackend'] = Engine.prototype.getRenderingBackend;
		Engine.prototype['copyToFS'] = Engine.prototype.copyToFS;
		Engine.prototype['requestQuit'] = Engine.prototype.requestQuit;
		Engine.prototype['installServiceWorker'] = Engine.prototype.installServiceWorker;
		// Also expose static methods as instance methods
		Engine.prototype['load'] = Engine.load;
		Engine.prototype['unload'] = Engine.unload;
		return new Engine(initConfig);
	}

	// Closure compiler exported static methods.
	SafeEngine['load'] = Engine.load;
	SafeEngine['unload'] = Engine.unload;

	// Feature-detection utilities.
	SafeEngine['isWebGLAvailable'] = Features.isWebGLAvailable;
	SafeEngine['isFetchAvailable'] = Features.isFetchAvailable;
	SafeEngine['isSecureContext'] = Features.isSecureContext;
	SafeEngine['isCrossOriginIsolated'] = Features.isCrossOriginIsolated;
	SafeEngine['isSharedArrayBufferAvailable'] = Features.isSharedArrayBufferAvailable;
	SafeEngine['isAudioWorkletAvailable'] = Features.isAudioWorkletAvailable;
	SafeEngine['getMissingFeatures'] = Features.getMissingFeatures;

	return SafeEngine;
}());
if (typeof window !== 'undefined') {
	window['Engine'] = Engine;
}
