/**************************************************************************/
/*  metal_acceleration_structure.cpp                                      */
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

#include "metal_acceleration_structure.h"

#include "drivers/metal/metal3_objects.h"
#include "drivers/metal/pixel_formats.h"

static MTL::AccelerationStructureUsage acceleration_structure_usage(BitField<RDD::AccelerationStructureFlagBits> p_flags) {
	MTL::AccelerationStructureUsage usage = MTL::AccelerationStructureUsageNone;
	if (p_flags.has_flag(RDD::ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT)) {
		usage |= MTL::AccelerationStructureUsageRefit;
	}
	if (p_flags.has_flag(RDD::ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT)) {
		usage |= MTL::AccelerationStructureUsagePreferFastBuild;
	}
	if (__builtin_available(macOS 26.0, iOS 26.0, tvOS 26.0, visionOS 26.0, *)) {
		if (p_flags.has_flag(RDD::ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT)) {
			usage |= MTL::AccelerationStructureUsagePreferFastIntersection;
		}
		if (p_flags.has_flag(RDD::ACCELERATION_STRUCTURE_LOW_MEMORY_BIT)) {
			usage |= MTL::AccelerationStructureUsageMinimizeMemory;
		}
	}
	// Metal does not require a build flag to compact an acceleration structure.
	return usage;
}

static RDD::AccelerationStructureID create_acceleration_structure(MTL::Device *p_device, MTL::AccelerationStructureDescriptor *p_descriptor) {
	const MTL::AccelerationStructureSizes sizes = p_device->accelerationStructureSizes(p_descriptor);
	ERR_FAIL_COND_V_MSG(sizes.buildScratchBufferSize > UINT32_MAX, RDD::AccelerationStructureID(), "Metal acceleration structure scratch size exceeds the rendering device limit.");
	NS::SharedPtr<MTL::AccelerationStructure> structure = NS::TransferPtr(p_device->newAccelerationStructure(sizes.accelerationStructureSize));
	ERR_FAIL_NULL_V_MSG(structure.get(), RDD::AccelerationStructureID(), "Could not allocate Metal acceleration structure.");
	MDAccelerationStructure *accel = memnew(MDAccelerationStructure);
	accel->structure = std::move(structure);
	accel->descriptor = NS::RetainPtr(p_descriptor);
	accel->scratch_size = sizes.buildScratchBufferSize;
	return RDD::AccelerationStructureID(accel);
}

RDD::AccelerationStructureID RenderingDeviceDriverMetal::blas_create(VectorView<AccelerationStructureGeometry> p_geometries, BitField<AccelerationStructureFlagBits> p_flags) {
	ERR_FAIL_COND_V(!has_feature(SUPPORTS_RAY_QUERY), AccelerationStructureID());

	LocalVector<const NS::Object *> geometries;
	geometries.reserve(p_geometries.size());
	for (uint32_t i = 0; i < p_geometries.size(); i++) {
		const AccelerationStructureGeometry &geometry = p_geometries[i];
		MTL::VertexFormat vertex_format = pixel_formats->getMTLVertexFormat(geometry.vertex_format);
		ERR_FAIL_COND_V_MSG(vertex_format == MTL::VertexFormatInvalid, AccelerationStructureID(), "Invalid vertex format for Metal BLAS.");

		MTL::AccelerationStructureTriangleGeometryDescriptor *triangle = MTL::AccelerationStructureTriangleGeometryDescriptor::descriptor();
		triangle->setVertexBuffer(rid::get<BufferInfo>(geometry.vertex_buffer)->buffer.get());
		triangle->setVertexBufferOffset(geometry.vertex_offset);
		triangle->setVertexStride(geometry.vertex_stride);
		triangle->setVertexFormat(static_cast<MTL::AttributeFormat>(vertex_format));
		triangle->setOpaque(geometry.flags.has_flag(ACCELERATION_STRUCTURE_GEOMETRY_OPAQUE_BIT));
		triangle->setAllowDuplicateIntersectionFunctionInvocation(!geometry.flags.has_flag(ACCELERATION_STRUCTURE_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT));
		if (geometry.index_buffer) {
			triangle->setIndexBuffer(rid::get<BufferInfo>(geometry.index_buffer)->buffer.get());
			triangle->setIndexBufferOffset(geometry.index_offset);
			triangle->setIndexType(geometry.index_format == INDEX_BUFFER_FORMAT_UINT16 ? MTL::IndexTypeUInt16 : MTL::IndexTypeUInt32);
			triangle->setTriangleCount(geometry.index_count / 3);
		} else {
			triangle->setTriangleCount(geometry.vertex_count / 3);
		}
		geometries.push_back(triangle);
	}

	MTL::PrimitiveAccelerationStructureDescriptor *descriptor = MTL::PrimitiveAccelerationStructureDescriptor::descriptor();
	descriptor->setGeometryDescriptors(NS::Array::array(geometries.ptr(), geometries.size()));
	descriptor->setUsage(acceleration_structure_usage(p_flags));
	return create_acceleration_structure(device, descriptor);
}

RDD::AccelerationStructureID RenderingDeviceDriverMetal::tlas_create(uint32_t p_max_instance_count, BitField<AccelerationStructureFlagBits> p_flags) {
	ERR_FAIL_COND_V(!has_feature(SUPPORTS_RAY_QUERY), AccelerationStructureID());
	MTL::InstanceAccelerationStructureDescriptor *descriptor = MTL::InstanceAccelerationStructureDescriptor::descriptor();
	descriptor->setInstanceDescriptorType(MTL::AccelerationStructureInstanceDescriptorTypeUserID);
	descriptor->setInstanceDescriptorStride(sizeof(MDAccelerationStructureInstance));
	descriptor->setInstanceCount(p_max_instance_count);
	descriptor->setUsage(acceleration_structure_usage(p_flags));
	return create_acceleration_structure(device, descriptor);
}

void RenderingDeviceDriverMetal::acceleration_structure_instance_write(uint8_t *r_driver_instance, const AccelerationStructureInstance &p_instance) {
	MDAccelerationStructureInstance instance = {};
	const Transform3D &transform = p_instance.transform;
	for (int i = 0; i < 3; i++) {
		const Vector3 column = transform.basis.get_column(i);
		instance.descriptor.transformationMatrix[i] = MTL::PackedFloat3(column.x, column.y, column.z);
	}
	instance.descriptor.transformationMatrix[3] = MTL::PackedFloat3(transform.origin.x, transform.origin.y, transform.origin.z);
	instance.descriptor.userID = p_instance.id & 0xFFFFFF; // Match RD's 24-bit Vulkan instance ID.
	instance.descriptor.mask = p_instance.blas ? p_instance.mask : 0;
	if (p_instance.flags.has_flag(ACCELERATION_STRUCTURE_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT)) {
		instance.descriptor.options |= MTL::AccelerationStructureInstanceOptionDisableTriangleCulling;
	}
	if (p_instance.flags.has_flag(ACCELERATION_STRUCTURE_INSTANCE_TRIANGLE_FLIP_FACING_BIT)) {
		instance.descriptor.options |= MTL::AccelerationStructureInstanceOptionTriangleFrontFacingWindingCounterClockwise;
	}
	if (p_instance.flags.has_flag(ACCELERATION_STRUCTURE_INSTANCE_FORCE_OPAQUE_BIT)) {
		instance.descriptor.options |= MTL::AccelerationStructureInstanceOptionOpaque;
	}
	if (p_instance.flags.has_flag(ACCELERATION_STRUCTURE_INSTANCE_FORCE_NO_OPAQUE_BIT)) {
		instance.descriptor.options |= MTL::AccelerationStructureInstanceOptionNonOpaque;
	}
	if (p_instance.blas) {
		instance.blas = rid::get<MDAccelerationStructure>(p_instance.blas)->structure.get();
	}
	memcpy(r_driver_instance, &instance, sizeof(instance));
}

void RenderingDeviceDriverMetal::acceleration_structure_free(AccelerationStructureID p_acceleration_structure) {
	memdelete(rid::get<MDAccelerationStructure>(p_acceleration_structure));
}

uint32_t RenderingDeviceDriverMetal::acceleration_structure_get_scratch_size_bytes(AccelerationStructureID p_acceleration_structure) {
	return rid::get<MDAccelerationStructure>(p_acceleration_structure)->scratch_size;
}

void RenderingDeviceDriverMetal::command_build_blas(CommandBufferID p_cmd_buffer, AccelerationStructureID p_acceleration_structure, BufferID p_scratch_buffer) {
	MDAccelerationStructure *blas = rid::get<MDAccelerationStructure>(p_acceleration_structure);
	rid::get<MTL3::MDCommandBuffer>(p_cmd_buffer)->build_acceleration_structure(*blas, rid::get<BufferInfo>(p_scratch_buffer)->buffer.get());
}

void RenderingDeviceDriverMetal::command_build_tlas(CommandBufferID p_cmd_buffer, AccelerationStructureID p_acceleration_structure, BufferID p_scratch_buffer, BufferID p_instance_buffer, uint32_t p_instance_offset, uint32_t p_instance_count) {
	MDAccelerationStructure *tlas = rid::get<MDAccelerationStructure>(p_acceleration_structure);
	MTL::InstanceAccelerationStructureDescriptor *descriptor = static_cast<MTL::InstanceAccelerationStructureDescriptor *>(tlas->descriptor.get());
	MTL::Buffer *buffer = rid::get<BufferInfo>(p_instance_buffer)->buffer.get();
	MDAccelerationStructureInstance *instances = reinterpret_cast<MDAccelerationStructureInstance *>(static_cast<uint8_t *>(buffer->contents()) + p_instance_offset);

	// The graph has not submitted this RD-owned range yet. Resolve each distinct
	// BLAS once, preserving instance ordinals even for inactive (mask zero) entries.
	tlas->bottom_levels.clear();
	HashMap<MTL::AccelerationStructure *, uint32_t> indices;
	for (uint32_t i = 0; i < p_instance_count; i++) {
		MTL::AccelerationStructure *blas = instances[i].blas;
		if (!blas) {
			continue;
		}
		uint32_t *index = indices.getptr(blas);
		if (!index) {
			index = &indices.insert(blas, tlas->bottom_levels.size())->value;
			tlas->bottom_levels.push_back(blas);
		}
		instances[i].descriptor.accelerationStructureIndex = *index;
	}

	descriptor->setInstancedAccelerationStructures(NS::Array::array(reinterpret_cast<NS::Object *const *>(tlas->bottom_levels.ptr()), tlas->bottom_levels.size()));
	descriptor->setInstanceCount(tlas->bottom_levels.is_empty() ? 0 : p_instance_count);
	descriptor->setInstanceDescriptorBuffer(buffer);
	descriptor->setInstanceDescriptorBufferOffset(p_instance_offset);
	rid::get<MTL3::MDCommandBuffer>(p_cmd_buffer)->build_acceleration_structure(*tlas, rid::get<BufferInfo>(p_scratch_buffer)->buffer.get());
	descriptor->setInstanceDescriptorBuffer(nullptr);
}

void MTL3::MDCommandBuffer::build_acceleration_structure(const MDAccelerationStructure &p_accel, MTL::Buffer *p_scratch) {
	end();
	MTL::AccelerationStructureCommandEncoder *encoder = command_buffer()->accelerationStructureCommandEncoder();
	if (MTL::Fence *fence = _fence_to_wait()) {
		encoder->waitForFence(fence);
	}
	p_accel.use_bottom_levels(encoder);
	encoder->buildAccelerationStructure(p_accel.structure.get(), p_accel.descriptor.get(), p_scratch, 0);
	if (MTL::Fence *fence = _fence_to_update()) {
		encoder->updateFence(fence);
	}
	encoder->endEncoding();
}
