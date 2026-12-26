/*
 * Draws on a Radeon with a Vulkan driver (Terakan, built from its fork of
 * Mesa) on xdrm_radeon (docs/radeon.md, step 14), as the desktop's compositor
 * would, and looks at what comes back pixel by pixel: a triangle's worth of
 * rectangles, a texture, blending. Says first what of Vulkan the compositor
 * asks for is there.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 *   cc -O2 -Wno-missing-field-initializers -o radeon-vk radeon-vk.c -lvulkan
 *   radeon-vk [any]	(any: another Vulkan driver will do too, to try this
 *			program itself)
 * The shaders, as glslangValidator -V made them of:
 *
 * tri.vert
 * #version 450
 * layout(location = 0) out vec2 uv;
 * layout(push_constant) uniform P { vec4 rect; vec4 colour; } p;
 * void main() {
 *     vec2 at = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
 *     uv = at;
 *     gl_Position = vec4(p.rect.xy + at * p.rect.zw, 0.0, 1.0);
 * }
 *
 * colour.frag
 * #version 450
 * layout(location = 0) in vec2 uv;
 * layout(location = 0) out vec4 c;
 * layout(push_constant) uniform P { vec4 rect; vec4 colour; } p;
 * void main() { c = p.colour; }
 *
 * picture.frag
 * #version 450
 * layout(location = 0) in vec2 uv;
 * layout(location = 0) out vec4 c;
 * layout(set = 0, binding = 0) uniform sampler2D t;
 * layout(push_constant) uniform P { vec4 rect; vec4 colour; } p;
 * void main() { c = texture(t, uv) * p.colour; }
 */
#include <vulkan/vulkan.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const uint32_t vs_rect[] = {
	0x07230203,0x00010000,0x0008000b,0x00000034,0x00000000,0x00020011,0x00000001,0x0006000b,
	0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
	0x0008000f,0x00000000,0x00000004,0x6e69616d,0x00000000,0x0000000c,0x00000016,0x0000001e,
	0x00030003,0x00000002,0x000001c2,0x00040005,0x00000004,0x6e69616d,0x00000000,0x00030005,
	0x00000009,0x00007461,0x00060005,0x0000000c,0x565f6c67,0x65747265,0x646e4978,0x00007865,
	0x00030005,0x00000016,0x00007675,0x00060005,0x0000001c,0x505f6c67,0x65567265,0x78657472,
	0x00000000,0x00060006,0x0000001c,0x00000000,0x505f6c67,0x7469736f,0x006e6f69,0x00070006,
	0x0000001c,0x00000001,0x505f6c67,0x746e696f,0x657a6953,0x00000000,0x00070006,0x0000001c,
	0x00000002,0x435f6c67,0x4470696c,0x61747369,0x0065636e,0x00070006,0x0000001c,0x00000003,
	0x435f6c67,0x446c6c75,0x61747369,0x0065636e,0x00030005,0x0000001e,0x00000000,0x00030005,
	0x00000020,0x00000050,0x00050006,0x00000020,0x00000000,0x74636572,0x00000000,0x00050006,
	0x00000020,0x00000001,0x6f6c6f63,0x00007275,0x00030005,0x00000022,0x00000070,0x00040047,
	0x0000000c,0x0000000b,0x0000002a,0x00040047,0x00000016,0x0000001e,0x00000000,0x00030047,
	0x0000001c,0x00000002,0x00050048,0x0000001c,0x00000000,0x0000000b,0x00000000,0x00050048,
	0x0000001c,0x00000001,0x0000000b,0x00000001,0x00050048,0x0000001c,0x00000002,0x0000000b,
	0x00000003,0x00050048,0x0000001c,0x00000003,0x0000000b,0x00000004,0x00030047,0x00000020,
	0x00000002,0x00050048,0x00000020,0x00000000,0x00000023,0x00000000,0x00050048,0x00000020,
	0x00000001,0x00000023,0x00000010,0x00020013,0x00000002,0x00030021,0x00000003,0x00000002,
	0x00030016,0x00000006,0x00000020,0x00040017,0x00000007,0x00000006,0x00000002,0x00040020,
	0x00000008,0x00000007,0x00000007,0x00040015,0x0000000a,0x00000020,0x00000001,0x00040020,
	0x0000000b,0x00000001,0x0000000a,0x0004003b,0x0000000b,0x0000000c,0x00000001,0x0004002b,
	0x0000000a,0x0000000e,0x00000001,0x00040020,0x00000015,0x00000003,0x00000007,0x0004003b,
	0x00000015,0x00000016,0x00000003,0x00040017,0x00000018,0x00000006,0x00000004,0x00040015,
	0x00000019,0x00000020,0x00000000,0x0004002b,0x00000019,0x0000001a,0x00000001,0x0004001c,
	0x0000001b,0x00000006,0x0000001a,0x0006001e,0x0000001c,0x00000018,0x00000006,0x0000001b,
	0x0000001b,0x00040020,0x0000001d,0x00000003,0x0000001c,0x0004003b,0x0000001d,0x0000001e,
	0x00000003,0x0004002b,0x0000000a,0x0000001f,0x00000000,0x0004001e,0x00000020,0x00000018,
	0x00000018,0x00040020,0x00000021,0x00000009,0x00000020,0x0004003b,0x00000021,0x00000022,
	0x00000009,0x00040020,0x00000023,0x00000009,0x00000018,0x0004002b,0x00000006,0x0000002d,
	0x00000000,0x0004002b,0x00000006,0x0000002e,0x3f800000,0x00040020,0x00000032,0x00000003,
	0x00000018,0x00050036,0x00000002,0x00000004,0x00000000,0x00000003,0x000200f8,0x00000005,
	0x0004003b,0x00000008,0x00000009,0x00000007,0x0004003d,0x0000000a,0x0000000d,0x0000000c,
	0x000500c7,0x0000000a,0x0000000f,0x0000000d,0x0000000e,0x0004006f,0x00000006,0x00000010,
	0x0000000f,0x0004003d,0x0000000a,0x00000011,0x0000000c,0x000500c3,0x0000000a,0x00000012,
	0x00000011,0x0000000e,0x0004006f,0x00000006,0x00000013,0x00000012,0x00050050,0x00000007,
	0x00000014,0x00000010,0x00000013,0x0003003e,0x00000009,0x00000014,0x0004003d,0x00000007,
	0x00000017,0x00000009,0x0003003e,0x00000016,0x00000017,0x00050041,0x00000023,0x00000024,
	0x00000022,0x0000001f,0x0004003d,0x00000018,0x00000025,0x00000024,0x0007004f,0x00000007,
	0x00000026,0x00000025,0x00000025,0x00000000,0x00000001,0x0004003d,0x00000007,0x00000027,
	0x00000009,0x00050041,0x00000023,0x00000028,0x00000022,0x0000001f,0x0004003d,0x00000018,
	0x00000029,0x00000028,0x0007004f,0x00000007,0x0000002a,0x00000029,0x00000029,0x00000002,
	0x00000003,0x00050085,0x00000007,0x0000002b,0x00000027,0x0000002a,0x00050081,0x00000007,
	0x0000002c,0x00000026,0x0000002b,0x00050051,0x00000006,0x0000002f,0x0000002c,0x00000000,
	0x00050051,0x00000006,0x00000030,0x0000002c,0x00000001,0x00070050,0x00000018,0x00000031,
	0x0000002f,0x00000030,0x0000002d,0x0000002e,0x00050041,0x00000032,0x00000033,0x0000001e,
	0x0000001f,0x0003003e,0x00000033,0x00000031,0x000100fd,0x00010038
};
static const uint32_t fs_colour[] = {
	0x07230203,0x00010000,0x0008000b,0x00000015,0x00000000,0x00020011,0x00000001,0x0006000b,
	0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
	0x0007000f,0x00000004,0x00000004,0x6e69616d,0x00000000,0x00000009,0x00000014,0x00030010,
	0x00000004,0x00000007,0x00030003,0x00000002,0x000001c2,0x00040005,0x00000004,0x6e69616d,
	0x00000000,0x00030005,0x00000009,0x00000063,0x00030005,0x0000000a,0x00000050,0x00050006,
	0x0000000a,0x00000000,0x74636572,0x00000000,0x00050006,0x0000000a,0x00000001,0x6f6c6f63,
	0x00007275,0x00030005,0x0000000c,0x00000070,0x00030005,0x00000014,0x00007675,0x00040047,
	0x00000009,0x0000001e,0x00000000,0x00030047,0x0000000a,0x00000002,0x00050048,0x0000000a,
	0x00000000,0x00000023,0x00000000,0x00050048,0x0000000a,0x00000001,0x00000023,0x00000010,
	0x00040047,0x00000014,0x0000001e,0x00000000,0x00020013,0x00000002,0x00030021,0x00000003,
	0x00000002,0x00030016,0x00000006,0x00000020,0x00040017,0x00000007,0x00000006,0x00000004,
	0x00040020,0x00000008,0x00000003,0x00000007,0x0004003b,0x00000008,0x00000009,0x00000003,
	0x0004001e,0x0000000a,0x00000007,0x00000007,0x00040020,0x0000000b,0x00000009,0x0000000a,
	0x0004003b,0x0000000b,0x0000000c,0x00000009,0x00040015,0x0000000d,0x00000020,0x00000001,
	0x0004002b,0x0000000d,0x0000000e,0x00000001,0x00040020,0x0000000f,0x00000009,0x00000007,
	0x00040017,0x00000012,0x00000006,0x00000002,0x00040020,0x00000013,0x00000001,0x00000012,
	0x0004003b,0x00000013,0x00000014,0x00000001,0x00050036,0x00000002,0x00000004,0x00000000,
	0x00000003,0x000200f8,0x00000005,0x00050041,0x0000000f,0x00000010,0x0000000c,0x0000000e,
	0x0004003d,0x00000007,0x00000011,0x00000010,0x0003003e,0x00000009,0x00000011,0x000100fd,
	0x00010038
};
static const uint32_t fs_picture[] = {
	0x07230203,0x00010000,0x0008000b,0x0000001d,0x00000000,0x00020011,0x00000001,0x0006000b,
	0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
	0x0007000f,0x00000004,0x00000004,0x6e69616d,0x00000000,0x00000009,0x00000011,0x00030010,
	0x00000004,0x00000007,0x00030003,0x00000002,0x000001c2,0x00040005,0x00000004,0x6e69616d,
	0x00000000,0x00030005,0x00000009,0x00000063,0x00030005,0x0000000d,0x00000074,0x00030005,
	0x00000011,0x00007675,0x00030005,0x00000014,0x00000050,0x00050006,0x00000014,0x00000000,
	0x74636572,0x00000000,0x00050006,0x00000014,0x00000001,0x6f6c6f63,0x00007275,0x00030005,
	0x00000016,0x00000070,0x00040047,0x00000009,0x0000001e,0x00000000,0x00040047,0x0000000d,
	0x00000021,0x00000000,0x00040047,0x0000000d,0x00000022,0x00000000,0x00040047,0x00000011,
	0x0000001e,0x00000000,0x00030047,0x00000014,0x00000002,0x00050048,0x00000014,0x00000000,
	0x00000023,0x00000000,0x00050048,0x00000014,0x00000001,0x00000023,0x00000010,0x00020013,
	0x00000002,0x00030021,0x00000003,0x00000002,0x00030016,0x00000006,0x00000020,0x00040017,
	0x00000007,0x00000006,0x00000004,0x00040020,0x00000008,0x00000003,0x00000007,0x0004003b,
	0x00000008,0x00000009,0x00000003,0x00090019,0x0000000a,0x00000006,0x00000001,0x00000000,
	0x00000000,0x00000000,0x00000001,0x00000000,0x0003001b,0x0000000b,0x0000000a,0x00040020,
	0x0000000c,0x00000000,0x0000000b,0x0004003b,0x0000000c,0x0000000d,0x00000000,0x00040017,
	0x0000000f,0x00000006,0x00000002,0x00040020,0x00000010,0x00000001,0x0000000f,0x0004003b,
	0x00000010,0x00000011,0x00000001,0x0004001e,0x00000014,0x00000007,0x00000007,0x00040020,
	0x00000015,0x00000009,0x00000014,0x0004003b,0x00000015,0x00000016,0x00000009,0x00040015,
	0x00000017,0x00000020,0x00000001,0x0004002b,0x00000017,0x00000018,0x00000001,0x00040020,
	0x00000019,0x00000009,0x00000007,0x00050036,0x00000002,0x00000004,0x00000000,0x00000003,
	0x000200f8,0x00000005,0x0004003d,0x0000000b,0x0000000e,0x0000000d,0x0004003d,0x0000000f,
	0x00000012,0x00000011,0x00050057,0x00000007,0x00000013,0x0000000e,0x00000012,0x00050041,
	0x00000019,0x0000001a,0x00000016,0x00000018,0x0004003d,0x00000007,0x0000001b,0x0000001a,
	0x00050085,0x00000007,0x0000001c,0x00000013,0x0000001b,0x0003003e,0x00000009,0x0000001c,
	0x000100fd,0x00010038
};

#define SIDE	256

static int failed;
static VkDevice dev;
static VkPhysicalDevice phys;

static void
expect(const char *what, long got, long least, long most)
{
	const int ok = got >= least && got <= most;

	if (!ok)
		failed++;
	if (ok)
		printf("%s: ok (%ld)\n", what, got);
	else
		printf("%s: NOT as it should be (%ld, should be %ld to %ld)\n",
		    what, got, least, most);
}

/* Stops at the first call of Vulkan's that fails: nothing after it means
 * anything. */
static void
must(VkResult r, const char *what)
{

	if (r == VK_SUCCESS)
		return;
	printf("%s: failed (%d)\nVulkan on the card: NOT PASSED\n", what, (int)r);
	exit(1);
}

static double
now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return ((double)t.tv_sec + (double)t.tv_nsec / 1e9);
}

static VkDeviceMemory
memory(VkMemoryRequirements need, VkMemoryPropertyFlags want)
{
	VkPhysicalDeviceMemoryProperties have;
	VkMemoryAllocateInfo info = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	VkDeviceMemory m;
	uint32_t i;

	vkGetPhysicalDeviceMemoryProperties(phys, &have);
	for (i = 0; i < have.memoryTypeCount; i++)
		if ((need.memoryTypeBits & 1u << i) != 0 &&
		    (have.memoryTypes[i].propertyFlags & want) == want)
			break;
	if (i == have.memoryTypeCount)
		must(VK_ERROR_FEATURE_NOT_PRESENT, "memory of the kind needed");
	info.allocationSize = need.size;
	info.memoryTypeIndex = i;
	must(vkAllocateMemory(dev, &info, NULL, &m), "memory");
	return (m);
}

struct picture {
	VkImage image;
	VkImageView view;
};

static struct picture
picture(uint32_t w, uint32_t h, VkImageUsageFlags usage)
{
	VkImageCreateInfo info = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	VkImageViewCreateInfo vinfo = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	VkMemoryRequirements need;
	struct picture p;

	info.imageType = VK_IMAGE_TYPE_2D;
	info.format = VK_FORMAT_R8G8B8A8_UNORM;
	info.extent.width = w;
	info.extent.height = h;
	info.extent.depth = 1;
	info.mipLevels = info.arrayLayers = 1;
	info.samples = VK_SAMPLE_COUNT_1_BIT;
	info.tiling = VK_IMAGE_TILING_OPTIMAL;
	info.usage = usage;
	must(vkCreateImage(dev, &info, NULL, &p.image), "a picture");
	vkGetImageMemoryRequirements(dev, p.image, &need);
	must(vkBindImageMemory(dev, p.image, memory(need,
	    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), 0), "a picture's memory");
	vinfo.image = p.image;
	vinfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vinfo.format = info.format;
	vinfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	vinfo.subresourceRange.levelCount = vinfo.subresourceRange.layerCount = 1;
	must(vkCreateImageView(dev, &vinfo, NULL, &p.view), "a view");
	return (p);
}

/* A buffer the processor reads and writes. */
static VkBuffer
buffer(VkDeviceSize bytes, void **at)
{
	VkBufferCreateInfo info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	VkMemoryRequirements need;
	VkDeviceMemory m;
	VkBuffer b;

	info.size = bytes;
	info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
	    VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	must(vkCreateBuffer(dev, &info, NULL, &b), "a buffer");
	vkGetBufferMemoryRequirements(dev, b, &need);
	m = memory(need, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
	    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	must(vkBindBufferMemory(dev, b, m, 0), "a buffer's memory");
	must(vkMapMemory(dev, m, 0, bytes, 0, at), "a buffer mapped");
	return (b);
}

static void
layout(VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to)
{
	VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };

	b.oldLayout = from;
	b.newLayout = to;
	b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = image;
	b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	b.subresourceRange.levelCount = b.subresourceRange.layerCount = 1;
	b.srcAccessMask = b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT |
	    VK_ACCESS_MEMORY_WRITE_BIT;
	vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
	    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

static VkShaderModule
shader(const uint32_t *code, size_t bytes)
{
	VkShaderModuleCreateInfo info = {
	    VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
	VkShaderModule m;

	info.codeSize = bytes;
	info.pCode = code;
	must(vkCreateShaderModule(dev, &info, NULL, &m), "a shader");
	return (m);
}

static VkPipeline
pipeline(VkRenderPass pass, VkPipelineLayout pl, VkShaderModule vs,
    VkShaderModule fs, int blend)
{
	VkPipelineShaderStageCreateInfo stages[2] = {
	    { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
	    { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO } };
	VkPipelineVertexInputStateCreateInfo vi = {
	    VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
	VkPipelineInputAssemblyStateCreateInfo ia = {
	    VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
	VkPipelineViewportStateCreateInfo vp = {
	    VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
	VkPipelineRasterizationStateCreateInfo rs = {
	    VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
	VkPipelineMultisampleStateCreateInfo ms = {
	    VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
	VkPipelineColorBlendAttachmentState att;
	VkPipelineColorBlendStateCreateInfo cbs = {
	    VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
	const VkDynamicState dynamic[2] = { VK_DYNAMIC_STATE_VIEWPORT,
	    VK_DYNAMIC_STATE_SCISSOR };
	VkPipelineDynamicStateCreateInfo ds = {
	    VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
	VkGraphicsPipelineCreateInfo info = {
	    VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
	VkPipeline p;

	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = vs;
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = fs;
	stages[0].pName = stages[1].pName = "main";
	ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
	vp.viewportCount = vp.scissorCount = 1;
	rs.polygonMode = VK_POLYGON_MODE_FILL;
	rs.cullMode = VK_CULL_MODE_NONE;
	rs.lineWidth = 1;
	ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	memset(&att, 0, sizeof(att));
	att.colorWriteMask = 0xf;
	att.blendEnable = blend;
	att.srcColorBlendFactor = att.srcAlphaBlendFactor =
	    VK_BLEND_FACTOR_SRC_ALPHA;
	att.dstColorBlendFactor = att.dstAlphaBlendFactor =
	    VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	cbs.attachmentCount = 1;
	cbs.pAttachments = &att;
	ds.dynamicStateCount = 2;
	ds.pDynamicStates = dynamic;
	info.stageCount = 2;
	info.pStages = stages;
	info.pVertexInputState = &vi;
	info.pInputAssemblyState = &ia;
	info.pViewportState = &vp;
	info.pRasterizationState = &rs;
	info.pMultisampleState = &ms;
	info.pColorBlendState = &cbs;
	info.pDynamicState = &ds;
	info.layout = pl;
	info.renderPass = pass;
	must(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &info, NULL, &p),
	    "a pipeline");
	return (p);
}

/* What the desktop's compositor asks of the device (vulkan_compositor.cc):
 * the first four it can't do without; with the rest its frames go to the
 * screen without a copy. */
static const char *const asked[] = {
	"VK_KHR_external_memory", "VK_KHR_external_memory_fd",
	"VK_KHR_dedicated_allocation", "VK_KHR_maintenance1",
	"VK_EXT_external_memory_dma_buf", "VK_EXT_image_drm_format_modifier",
	"VK_EXT_queue_family_foreign",
};

int
main(int argc, char **argv)
{
	const int any = argc > 1 && strcmp(argv[1], "any") == 0;
	VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
	VkInstanceCreateInfo iinfo = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
	VkInstance inst;
	VkPhysicalDevice devices[8];
	VkPhysicalDeviceProperties props;
	VkExtensionProperties *exts;
	VkQueueFamilyProperties families[8];
	VkDeviceQueueCreateInfo qinfo = {
	    VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
	VkDeviceCreateInfo dinfo = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
	VkQueue queue;
	VkCommandPoolCreateInfo pinfo = {
	    VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
	VkCommandPool pool;
	VkCommandBufferAllocateInfo cinfo = {
	    VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
	VkCommandBuffer cb;
	VkCommandBufferBeginInfo begin = {
	    VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
	VkAttachmentDescription att;
	VkAttachmentReference ref = { 0,
	    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
	VkSubpassDescription sub;
	VkRenderPassCreateInfo rinfo = {
	    VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
	VkRenderPass pass;
	VkFramebufferCreateInfo finfo = {
	    VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
	VkFramebuffer fb;
	VkDescriptorSetLayoutBinding binding;
	VkDescriptorSetLayoutCreateInfo linfo = {
	    VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
	VkDescriptorSetLayout set_layout;
	VkPushConstantRange range = { VK_SHADER_STAGE_VERTEX_BIT |
	    VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32 };
	VkPipelineLayoutCreateInfo plinfo = {
	    VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
	VkPipelineLayout pl;
	VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
	    1 };
	VkDescriptorPoolCreateInfo dpinfo = {
	    VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
	VkDescriptorPool dpool;
	VkDescriptorSetAllocateInfo sinfo = {
	    VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
	VkDescriptorSet set;
	VkSamplerCreateInfo sminfo = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
	VkSampler sampler;
	VkDescriptorImageInfo dimage;
	VkWriteDescriptorSet write = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
	VkRenderPassBeginInfo rbegin = {
	    VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
	VkClearValue clear;
	VkViewport viewport = { 0, 0, SIDE, SIDE, 0, 1 };
	VkRect2D all = { { 0, 0 }, { SIDE, SIDE } };
	VkBufferImageCopy region;
	VkSubmitInfo submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
	VkFenceCreateInfo fninfo = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
	VkFence fence;
	VkPipeline p_colour, p_picture;
	VkBuffer up, down;
	struct picture target, tex;
	void *up_at, *down_at;
	const uint32_t *px;
	uint32_t n, i, j, family = 0, have;
	float pc[8];
	long red, blue, green, mixed, other, wrong;
	double t0;
	int x, y, frame;

	setvbuf(stdout, NULL, _IOLBF, 0);
	app.apiVersion = VK_API_VERSION_1_0;
	iinfo.pApplicationInfo = &app;
	must(vkCreateInstance(&iinfo, NULL, &inst), "Vulkan itself");
	n = 8;
	(void)vkEnumeratePhysicalDevices(inst, &n, devices);
	phys = VK_NULL_HANDLE;
	for (i = 0; i < n; i++) {
		vkGetPhysicalDeviceProperties(devices[i], &props);
		printf("a device of Vulkan's: %s (0x%x:0x%x), Vulkan %u.%u\n",
		    props.deviceName, props.vendorID, props.deviceID,
		    VK_API_VERSION_MAJOR(props.apiVersion),
		    VK_API_VERSION_MINOR(props.apiVersion));
		if (phys == VK_NULL_HANDLE && (any ? 1 :
		    props.vendorID == 0x1002 &&
		    props.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU))
			phys = devices[i];
	}
	if (phys == VK_NULL_HANDLE) {
		printf("the card is not among them: NOT PASSED\n");
		return (1);
	}
	vkGetPhysicalDeviceProperties(phys, &props);
	printf("Vulkan draws with: %s\n", props.deviceName);
	n = 0;
	(void)vkEnumerateDeviceExtensionProperties(phys, NULL, &n, NULL);
	exts = calloc(n + 1, sizeof(*exts));
	(void)vkEnumerateDeviceExtensionProperties(phys, NULL, &n, exts);
	for (i = 0; i < sizeof(asked) / sizeof(asked[0]); i++) {
		for (have = 0, j = 0; j < n; j++)
			have |= strcmp(exts[j].extensionName, asked[i]) == 0;
		printf("  the compositor asks for %s: %s\n", asked[i], have ?
		    "there" : i < 4 ? "NOT there, and it can't do without" :
		    "not there (frames would be copied to the screen)");
	}
	n = 8;
	vkGetPhysicalDeviceQueueFamilyProperties(phys, &n, families);
	for (i = 0; i < n; i++)
		if ((families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0) {
			family = i;
			break;
		}
	pc[0] = 1;
	qinfo.queueFamilyIndex = family;
	qinfo.queueCount = 1;
	qinfo.pQueuePriorities = pc;
	dinfo.queueCreateInfoCount = 1;
	dinfo.pQueueCreateInfos = &qinfo;
	must(vkCreateDevice(phys, &dinfo, NULL, &dev), "the device");
	vkGetDeviceQueue(dev, family, 0, &queue);
	pinfo.queueFamilyIndex = family;
	pinfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	must(vkCreateCommandPool(dev, &pinfo, NULL, &pool), "a command pool");
	cinfo.commandPool = pool;
	cinfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	cinfo.commandBufferCount = 1;
	must(vkAllocateCommandBuffers(dev, &cinfo, &cb), "a command buffer");

	target = picture(SIDE, SIDE, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
	    VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
	tex = picture(4, 4, VK_IMAGE_USAGE_SAMPLED_BIT |
	    VK_IMAGE_USAGE_TRANSFER_DST_BIT);
	up = buffer(64, &up_at);
	down = buffer(SIDE * SIDE * 4, &down_at);
	/* A texture of 4 by 4: green, its top left quarter half see-through. */
	for (i = 0; i < 16; i++)
		((uint32_t *)up_at)[i] = i % 4 < 2 && i / 4 < 2 ? 0x8000ff00 :
		    0xff00ff00;

	memset(&att, 0, sizeof(att));
	att.format = VK_FORMAT_R8G8B8A8_UNORM;
	att.samples = VK_SAMPLE_COUNT_1_BIT;
	att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	memset(&sub, 0, sizeof(sub));
	sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	sub.colorAttachmentCount = 1;
	sub.pColorAttachments = &ref;
	rinfo.attachmentCount = 1;
	rinfo.pAttachments = &att;
	rinfo.subpassCount = 1;
	rinfo.pSubpasses = &sub;
	must(vkCreateRenderPass(dev, &rinfo, NULL, &pass), "a render pass");
	finfo.renderPass = pass;
	finfo.attachmentCount = 1;
	finfo.pAttachments = &target.view;
	finfo.width = finfo.height = SIDE;
	finfo.layers = 1;
	must(vkCreateFramebuffer(dev, &finfo, NULL, &fb), "a framebuffer");

	memset(&binding, 0, sizeof(binding));
	binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	binding.descriptorCount = 1;
	binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
	linfo.bindingCount = 1;
	linfo.pBindings = &binding;
	must(vkCreateDescriptorSetLayout(dev, &linfo, NULL, &set_layout),
	    "a descriptor set layout");
	plinfo.setLayoutCount = 1;
	plinfo.pSetLayouts = &set_layout;
	plinfo.pushConstantRangeCount = 1;
	plinfo.pPushConstantRanges = &range;
	must(vkCreatePipelineLayout(dev, &plinfo, NULL, &pl),
	    "a pipeline layout");
	dpinfo.maxSets = 1;
	dpinfo.poolSizeCount = 1;
	dpinfo.pPoolSizes = &size;
	must(vkCreateDescriptorPool(dev, &dpinfo, NULL, &dpool),
	    "a descriptor pool");
	sinfo.descriptorPool = dpool;
	sinfo.descriptorSetCount = 1;
	sinfo.pSetLayouts = &set_layout;
	must(vkAllocateDescriptorSets(dev, &sinfo, &set), "a descriptor set");
	sminfo.magFilter = sminfo.minFilter = VK_FILTER_NEAREST;
	sminfo.addressModeU = sminfo.addressModeV = sminfo.addressModeW =
	    VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	must(vkCreateSampler(dev, &sminfo, NULL, &sampler), "a sampler");
	dimage.sampler = sampler;
	dimage.imageView = tex.view;
	dimage.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	write.dstSet = set;
	write.descriptorCount = 1;
	write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	write.pImageInfo = &dimage;
	vkUpdateDescriptorSets(dev, 1, &write, 0, NULL);

	t0 = now();
	p_colour = pipeline(pass, pl, shader(vs_rect, sizeof(vs_rect)),
	    shader(fs_colour, sizeof(fs_colour)), 0);
	p_picture = pipeline(pass, pl, shader(vs_rect, sizeof(vs_rect)),
	    shader(fs_picture, sizeof(fs_picture)), 1);
	printf("  the two pipelines took %.1f ms to make\n", (now() - t0) * 1e3);
	must(vkCreateFence(dev, &fninfo, NULL, &fence), "a fence");

	/*
	 * Blue all over; a red rectangle in the left half's middle (64 to 128
	 * across, 64 to 192 down); the texture over the right half, blended:
	 * green, and where it is half see-through, green over blue.
	 * Twice: the second frame has nothing left to set up.
	 */
	for (frame = 0; frame < 2; frame++) {
		t0 = now();
		must(vkBeginCommandBuffer(cb, &begin), "commands begun");
		if (frame == 0) {
			layout(cb, tex.image, VK_IMAGE_LAYOUT_UNDEFINED,
			    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
			memset(&region, 0, sizeof(region));
			region.imageSubresource.aspectMask =
			    VK_IMAGE_ASPECT_COLOR_BIT;
			region.imageSubresource.layerCount = 1;
			region.imageExtent.width = region.imageExtent.height = 4;
			region.imageExtent.depth = 1;
			vkCmdCopyBufferToImage(cb, up, tex.image,
			    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
			layout(cb, tex.image,
			    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		}
		memset(&clear, 0, sizeof(clear));
		clear.color.float32[2] = clear.color.float32[3] = 1;
		rbegin.renderPass = pass;
		rbegin.framebuffer = fb;
		rbegin.renderArea = all;
		rbegin.clearValueCount = 1;
		rbegin.pClearValues = &clear;
		vkCmdBeginRenderPass(cb, &rbegin, VK_SUBPASS_CONTENTS_INLINE);
		vkCmdSetViewport(cb, 0, 1, &viewport);
		vkCmdSetScissor(cb, 0, 1, &all);
		vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p_colour);
		pc[0] = -0.5f, pc[1] = -0.5f, pc[2] = 0.5f, pc[3] = 1;
		pc[4] = 1, pc[5] = 0, pc[6] = 0, pc[7] = 1;
		vkCmdPushConstants(cb, pl, range.stageFlags, 0, 32, pc);
		vkCmdDraw(cb, 4, 1, 0, 0);
		vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
		    p_picture);
		vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl,
		    0, 1, &set, 0, NULL);
		pc[0] = 0, pc[1] = -1, pc[2] = 1, pc[3] = 2;
		pc[4] = pc[5] = pc[6] = pc[7] = 1;
		vkCmdPushConstants(cb, pl, range.stageFlags, 0, 32, pc);
		vkCmdDraw(cb, 4, 1, 0, 0);
		vkCmdEndRenderPass(cb);
		memset(&region, 0, sizeof(region));
		region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		region.imageSubresource.layerCount = 1;
		region.imageExtent.width = region.imageExtent.height = SIDE;
		region.imageExtent.depth = 1;
		vkCmdCopyImageToBuffer(cb, target.image,
		    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, down, 1, &region);
		must(vkEndCommandBuffer(cb), "commands ended");
		submit.commandBufferCount = 1;
		submit.pCommandBuffers = &cb;
		memset(down_at, 0x5a, SIDE * SIDE * 4);
		must(vkResetFences(dev, 1, &fence), "a fence reset");
		must(vkQueueSubmit(queue, 1, &submit, fence), "commands sent");
		must(vkWaitForFences(dev, 1, &fence, VK_TRUE, 10000000000ull),
		    "the card done with them, within 10 s");
		printf("  frame %d took %.1f ms\n", frame + 1, (now() - t0) * 1e3);

		px = down_at;
		red = blue = green = mixed = other = wrong = 0;
		for (y = 0; y < SIDE; y++)
			for (x = 0; x < SIDE; x++) {
				const uint32_t v = px[y * SIDE + x];
				const int in_red = x >= 64 && x < 128 &&
				    y >= 64 && y < 192;
				const int in_mixed = x >= 128 && x < 192 &&
				    y < 128;
				const uint32_t g = v >> 8 & 0xff, b = v >> 16 &
				    0xff;

				if (v == 0xff0000ff) {
					red++;
					wrong += !in_red;
				} else if (v == 0xffff0000) {
					blue++;
					wrong += in_red || x >= 128;
				} else if (v == 0xff00ff00) {
					green++;
					wrong += x < 128 || in_mixed;
				} else if ((v & 0xff) == 0 && g >= 126 &&
				    g <= 130 && b >= 125 && b <= 129) {
					mixed++;	/* (half of each) */
					wrong += !in_mixed;
				} else
					other++;
			}
		expect("red pixels", red, 64 * 128, 64 * 128);
		expect("blue pixels", blue, 128 * SIDE - 64 * 128,
		    128 * SIDE - 64 * 128);
		expect("green pixels", green, 128 * SIDE - 64 * 128,
		    128 * SIDE - 64 * 128);
		expect("green over blue, half and half", mixed, 64 * 128,
		    64 * 128);
		expect("any other", other, 0, 0);
		expect("in the wrong place", wrong, 0, 0);
	}
	must(vkDeviceWaitIdle(dev), "the device idle");
	printf("%s\n", failed ? "Vulkan on the card: NOT PASSED" :
	    "Vulkan on the card: PASSED");
	return (failed != 0);
}
