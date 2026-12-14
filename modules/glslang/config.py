def can_build(env, platform):
    # Only RenderingDevice backends use glslang. OpenGL does not use it.
    if platform == "web":
        return env["rendering_device"] and env["webgpu"]
    return env["vulkan"] or env["d3d12"] or env["metal"]


def configure(env):
    pass
