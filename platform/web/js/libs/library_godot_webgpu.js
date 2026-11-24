/**************************************************************************/
/*  library_godot_webgpu.js                                               */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

const GodotWebGPU = {
	godot_webgpu_has_bootstrap_device__proxy: 'sync',
	godot_webgpu_has_bootstrap_device__sig: 'i',
	godot_webgpu_has_bootstrap_device: function () {
		return Module['preinitializedWebGPUDevice'] ? 1 : 0;
	},

	godot_webgpu_has_texture_formats_tier2__proxy: 'sync',
	godot_webgpu_has_texture_formats_tier2__sig: 'i',
	godot_webgpu_has_texture_formats_tier2: function () {
		const device = Module['preinitializedWebGPUDevice'];
		return device && device['features'] && device['features']['has']('texture-formats-tier2') ? 1 : 0;
	},

	godot_webgpu_has_texture_component_swizzle__proxy: 'sync',
	godot_webgpu_has_texture_component_swizzle__sig: 'i',
	godot_webgpu_has_texture_component_swizzle: function () {
		const device = Module['preinitializedWebGPUDevice'];
		return device && device['features'] && device['features']['has']('texture-component-swizzle') ? 1 : 0;
	},

	godot_webgpu_replay_render_pass__deps: ['$WebGPU'],
	godot_webgpu_replay_render_pass__sig: 'vppi',
	godot_webgpu_replay_render_pass: function (passPtr, wordsPtr, wordCount) {
		const pass = WebGPU.getJsObject(passPtr);
		const u32 = HEAPU32;
		const i32 = HEAP32;
		const f32 = HEAPF32;
		const u64Scale = 4294967296;
		let idx = wordsPtr >>> 2;
		const end = idx + (wordCount >>> 0);
		while (idx < end) {
			switch (u32[idx++]) {
				case 1: // OP_SET_PIPELINE
					pass.setPipeline(WebGPU.getJsObject(u32[idx++]));
					break;
				case 2: { // OP_SET_BIND_GROUP
					const slot = u32[idx++];
					const group = WebGPU.getJsObject(u32[idx++]);
					const dynamicCount = u32[idx++];
					if (dynamicCount === 0) {
						pass.setBindGroup(slot, group);
					} else {
						pass.setBindGroup(slot, group, u32, idx, dynamicCount);
						idx += dynamicCount;
					}
					break;
				}
				case 3: { // OP_SET_VERTEX_BUFFER
					const slot = u32[idx++];
					const buffer = WebGPU.getJsObject(u32[idx++]);
					const offset = u32[idx++] + u32[idx++] * u64Scale;
					const sizeLo = u32[idx++];
					const sizeHi = u32[idx++];
					const size = sizeLo === 0xffffffff && sizeHi === 0xffffffff ? undefined : sizeLo + sizeHi * u64Scale;
					pass.setVertexBuffer(slot, buffer, offset, size);
					break;
				}
				case 4: { // OP_SET_INDEX_BUFFER
					const buffer = WebGPU.getJsObject(u32[idx++]);
					const format = u32[idx++] === 0 ? 'uint16' : 'uint32';
					const offset = u32[idx++] + u32[idx++] * u64Scale;
					const sizeLo = u32[idx++];
					const sizeHi = u32[idx++];
					const size = sizeLo === 0xffffffff && sizeHi === 0xffffffff ? undefined : sizeLo + sizeHi * u64Scale;
					pass.setIndexBuffer(buffer, format, offset, size);
					break;
				}
				case 5: // OP_SET_VIEWPORT
					pass.setViewport(f32[idx++], f32[idx++], f32[idx++], f32[idx++], f32[idx++], f32[idx++]);
					break;
				case 6: // OP_SET_SCISSOR
					pass.setScissorRect(u32[idx++], u32[idx++], u32[idx++], u32[idx++]);
					break;
				case 7: // OP_SET_BLEND_CONSTANT
					pass.setBlendConstant({ r: f32[idx++], g: f32[idx++], b: f32[idx++], a: f32[idx++] });
					break;
				case 8: // OP_SET_STENCIL_REF
					pass.setStencilReference(u32[idx++]);
					break;
				case 9: // OP_DRAW
					pass.draw(u32[idx++], u32[idx++], u32[idx++], u32[idx++]);
					break;
				case 10: // OP_DRAW_INDEXED
					pass.drawIndexed(u32[idx++], u32[idx++], u32[idx++], i32[idx++], u32[idx++]);
					break;
				case 11: { // OP_DRAW_INDIRECT
					const buffer = WebGPU.getJsObject(u32[idx++]);
					const offset = u32[idx++] + u32[idx++] * u64Scale;
					pass.drawIndirect(buffer, offset);
					break;
				}
				case 12: { // OP_DRAW_INDEXED_INDIRECT
					const buffer = WebGPU.getJsObject(u32[idx++]);
					const offset = u32[idx++] + u32[idx++] * u64Scale;
					pass.drawIndexedIndirect(buffer, offset);
					break;
				}
				default:
					throw new Error('Unknown Godot WebGPU render batch opcode.');
			}
		}
	},

	// emdawnwebgpu v20250531 omits WGPUTextureViewDescriptor.usage in wgpuTextureCreateView,
	// preventing narrowed sRGB sampling/attachment views on StorageBinding textures, and
	// lacks the optional texture-component-swizzle descriptor chain.
	godot_webgpu_texture_create_view__deps: ['$WebGPU', 'emwgpuCreateTextureView'],
	godot_webgpu_texture_create_view__proxy: 'sync',
	godot_webgpu_texture_create_view__sig: 'ppiiiiiiiii',
	godot_webgpu_texture_create_view: function (texturePtr, format, dimension, baseMipLevel, mipLevelCount, baseArrayLayer, arrayLayerCount, aspect, usage, swizzleMode) {
		const mipCount = mipLevelCount >>> 0;
		const layerCount = arrayLayerCount >>> 0;
		const viewUsage = usage >>> 0;
		const desc = {
			'format': WebGPU.TextureFormat[format >>> 0],
			'dimension': WebGPU.TextureViewDimension[dimension >>> 0],
			'baseMipLevel': baseMipLevel >>> 0,
			'mipLevelCount': mipCount === 0xffffffff ? undefined : mipCount,
			'baseArrayLayer': baseArrayLayer >>> 0,
			'arrayLayerCount': layerCount === 0xffffffff ? undefined : layerCount,
			'aspect': WebGPU.TextureAspect[aspect >>> 0],
		};
		if (viewUsage !== 0) {
			desc['usage'] = viewUsage;
		}
		if ((swizzleMode >>> 0) === 1) {
			desc['swizzle'] = 'rgb1';
		}
		const texture = WebGPU.getJsObject(texturePtr);
		const view = texture.createView(desc);
		const ptr = _emwgpuCreateTextureView(0);
		WebGPU.Internals.jsObjectInsert(ptr, view);
		return ptr;
	},
};

mergeInto(LibraryManager.library, GodotWebGPU);
