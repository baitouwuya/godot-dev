# Slim Godot 4.8 WebGPU-only 3D release build profile.
# Pass optimize=speed on the CLI to override the Web platform's size default (-Os).
#   scons platform=web target=template_release threads=yes webgpu_precompile_shaders=yes profile=platform/web/slim_webgpu.py optimize=speed -j8
#
# Drops WebGL2/GLES3, ICU/HarfBuzz (uses lightweight FreeType text_server_fb),
# duplicate physics engines (keeps GodotPhysics3D), and heavy unused runtime modules
# while retaining full WebGPU Forward+/Mobile 3D rendering, GDScript, audio, WebP, and Basis Universal.

webgpu = "yes"
rendering_device = "yes"  # Derived from webgpu on Web.
forward_plus_renderer = "yes"
forward_mobile_renderer = "yes"
opengl3 = "no"
lto = "thin"
# Use -O3 with ThinLTO so hot WebGPU rendering/culling loops stay aggressively
# inlined and SIMD-vectorized while module pruning + compressed WGSL keep size small.
optimize = "speed"
debug_symbols = "no"
# Optional for clean CI builds (triggers full recompile):
# deprecated = "no"
# minizip = "no"

# Lightweight text rendering (drops ~4.6 MiB icudt_godot.dat + HarfBuzz/ICU4C).
module_text_server_adv_enabled = "no"
module_text_server_fb_enabled = "yes"

# Keep GodotPhysics3D; drop Jolt and 2D physics.
module_jolt_physics_enabled = "no"
module_godot_physics_2d_enabled = "no"

# Drop heavy runtime modules not needed by pre-imported 3D Web scenes.
module_gltf_enabled = "no"
module_visual_shader_enabled = "no"
module_navigation_2d_enabled = "no"
module_navigation_3d_enabled = "no"
module_csg_enabled = "no"
module_gridmap_enabled = "no"
module_openxr_enabled = "no"
module_mobile_vr_enabled = "no"
module_multiplayer_enabled = "no"
module_enet_enabled = "no"
module_webrtc_enabled = "no"
module_websocket_enabled = "no"
module_upnp_enabled = "no"
module_theora_enabled = "no"
module_svg_enabled = "no"
