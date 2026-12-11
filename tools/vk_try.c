/*
 * vk_try: does Vulkan on the Intel GPU work? Draws nothing on the screen.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 *   vk_try [--any]	(--any: whatever device there is)
 * Fills memory, clears an image, runs a compute shader, and looks at what
 * came out. Exit 0: all as it should be.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#include "vk_try.h"	/* vk_try.comp, compiled */

#define SIZE	(256 * 256 * 4)
#define WORDS	(SIZE / 4)
#define CHECK(x) do {							\
	VkResult r_ = (x);						\
	if (r_ != VK_SUCCESS) {						\
		printf("FAILED: %s: %d\n", #x, r_);			\
		exit(1);						\
	}								\
} while (0)

static VkPhysicalDevice phys;
static VkDevice dev;
static VkQueue queue;
static VkCommandBuffer cb;

static VkDeviceMemory
memory(VkMemoryRequirements req, VkMemoryPropertyFlags want)
{
	VkPhysicalDeviceMemoryProperties p;
	VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	VkDeviceMemory m;
	uint32_t i;

	vkGetPhysicalDeviceMemoryProperties(phys, &p);
	for (i = 0; i < p.memoryTypeCount; i++)
		if ((req.memoryTypeBits & 1u << i) &&
		    (p.memoryTypes[i].propertyFlags & want) == want)
			break;
	if (i == p.memoryTypeCount) {
		printf("FAILED: no such memory\n");
		exit(1);
	}
	ai.allocationSize = req.size;
	ai.memoryTypeIndex = i;
	CHECK(vkAllocateMemory(dev, &ai, NULL, &m));
	return (m);
}

static void
begin(void)
{
	VkCommandBufferBeginInfo bi = {
		VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };

	CHECK(vkBeginCommandBuffer(cb, &bi));
}

static void
barrier(VkImage image, VkImageLayout from, VkImageLayout to)
{
	VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
	VkImageMemoryBarrier ib = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };

	mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
	mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT |
	    VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
	ib.srcAccessMask = mb.srcAccessMask;
	ib.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT |
	    VK_ACCESS_MEMORY_WRITE_BIT;
	ib.oldLayout = from;
	ib.newLayout = to;
	ib.image = image;
	ib.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	ib.subresourceRange.levelCount = ib.subresourceRange.layerCount = 1;
	vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
	    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
	    0, 1, &mb, 0, NULL, image != VK_NULL_HANDLE, &ib);
}

static void
submit(void)
{
	VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
	VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
	VkFence f;

	barrier(VK_NULL_HANDLE, 0, 0);
	CHECK(vkEndCommandBuffer(cb));
	CHECK(vkCreateFence(dev, &fi, NULL, &f));
	si.commandBufferCount = 1;
	si.pCommandBuffers = &cb;
	CHECK(vkQueueSubmit(queue, 1, &si, f));
	CHECK(vkWaitForFences(dev, 1, &f, VK_TRUE, 10000000000ull));
	vkDestroyFence(dev, f, NULL);
}

/* Whether each word is first + i * step. */
static bool
look(const char *what, volatile uint32_t *p, uint32_t first, uint32_t step)
{
	uint32_t i;

	for (i = 0; i < WORDS; i++)
		if (p[i] != first + i * step) {
			printf("%s: WRONG: word %u is %08x, not %08x\n", what,
			    i, p[i], first + i * step);
			return (false);
		}
	printf("%s: right\n", what);
	return (true);
}

static VkPipelineLayout layout;
static VkDescriptorSet set;

static VkPipeline
shader(VkBuffer buf)
{
	VkDescriptorSetLayoutBinding b = { 0,
	    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT,
	    NULL };
	VkDescriptorSetLayoutCreateInfo li = {
	    VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
	VkPipelineLayoutCreateInfo pi = {
	    VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
	VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 };
	VkDescriptorPoolCreateInfo di = {
	    VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
	VkDescriptorSetAllocateInfo ai = {
	    VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
	VkShaderModuleCreateInfo mi = {
	    VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
	VkComputePipelineCreateInfo ci = {
	    VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
	VkDescriptorBufferInfo bi = { buf, 0, VK_WHOLE_SIZE };
	VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
	VkDescriptorSetLayout sl;
	VkDescriptorPool pool;
	VkPipeline p;

	li.bindingCount = 1;
	li.pBindings = &b;
	CHECK(vkCreateDescriptorSetLayout(dev, &li, NULL, &sl));
	pi.setLayoutCount = 1;
	pi.pSetLayouts = &sl;
	CHECK(vkCreatePipelineLayout(dev, &pi, NULL, &layout));
	di.maxSets = di.poolSizeCount = 1;
	di.pPoolSizes = &ps;
	CHECK(vkCreateDescriptorPool(dev, &di, NULL, &pool));
	ai.descriptorPool = pool;
	ai.descriptorSetCount = 1;
	ai.pSetLayouts = &sl;
	CHECK(vkAllocateDescriptorSets(dev, &ai, &set));
	w.dstSet = set;
	w.descriptorCount = 1;
	w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	w.pBufferInfo = &bi;
	vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);
	mi.codeSize = sizeof(vk_try_comp);
	mi.pCode = vk_try_comp;
	ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
	ci.stage.pName = "main";
	ci.layout = layout;
	CHECK(vkCreateShaderModule(dev, &mi, NULL, &ci.stage.module));
	CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &p));
	return (p);
}

int
main(int argc, char **argv)
{
	bool any = argc > 1 && strcmp(argv[1], "--any") == 0, ok;
	VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
	VkInstanceCreateInfo ii = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
	VkDeviceQueueCreateInfo qi = {
	    VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
	VkDeviceCreateInfo di = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
	VkCommandPoolCreateInfo pi = {
	    VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
	VkCommandBufferAllocateInfo ca = {
	    VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
	VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	VkImageCreateInfo mi = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	VkClearColorValue colour = { .uint32 = { 0x11, 0x22, 0x33, 0x44 } };
	VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0,
	    1 };
	VkBufferImageCopy copy = { .imageSubresource = {
	    VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { 256, 256,
	    1 } };
	VkPhysicalDeviceProperties props;
	VkPhysicalDevice all[8];
	VkMemoryRequirements req;
	VkCommandPool pool;
	VkDeviceMemory m;
	VkInstance inst;
	VkPipeline pipe;
	VkBuffer buf;
	VkImage image;
	uint32_t *p, n = 8, i;
	float one = 1;

	setvbuf(stdout, NULL, _IOLBF, 0);
	app.apiVersion = VK_API_VERSION_1_1;
	ii.pApplicationInfo = &app;
	CHECK(vkCreateInstance(&ii, NULL, &inst));
	if (vkEnumeratePhysicalDevices(inst, &n, all) < 0)
		n = 0;
	for (i = 0; i < n; i++) {
		vkGetPhysicalDeviceProperties(all[i], &props);
		printf("device: %s\n", props.deviceName);
		if (phys == VK_NULL_HANDLE && (any || props.vendorID == 0x8086))
			phys = all[i];
	}
	if (phys == VK_NULL_HANDLE) {
		printf("FAILED: Vulkan sees no Intel GPU\n");
		return (1);
	}
	qi.queueCount = 1;
	qi.pQueuePriorities = &one;
	di.queueCreateInfoCount = 1;
	di.pQueueCreateInfos = &qi;
	CHECK(vkCreateDevice(phys, &di, NULL, &dev));
	vkGetDeviceQueue(dev, 0, 0, &queue);
	pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	CHECK(vkCreateCommandPool(dev, &pi, NULL, &pool));
	ca.commandPool = pool;
	ca.commandBufferCount = 1;
	CHECK(vkAllocateCommandBuffers(dev, &ca, &cb));

	bi.size = SIZE;
	bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT |
	    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	CHECK(vkCreateBuffer(dev, &bi, NULL, &buf));
	vkGetBufferMemoryRequirements(dev, buf, &req);
	m = memory(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
	    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	CHECK(vkBindBufferMemory(dev, buf, m, 0));
	CHECK(vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, (void **)&p));
	printf("device made\n");

	begin();
	vkCmdFillBuffer(cb, buf, 0, VK_WHOLE_SIZE, 0x12345678);
	submit();
	ok = look("fill", p, 0x12345678, 0);

	mi.imageType = VK_IMAGE_TYPE_2D;
	mi.format = VK_FORMAT_R8G8B8A8_UINT;
	mi.extent = copy.imageExtent;
	mi.mipLevels = mi.arrayLayers = mi.samples = 1;
	mi.tiling = VK_IMAGE_TILING_OPTIMAL;
	mi.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
	    VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	CHECK(vkCreateImage(dev, &mi, NULL, &image));
	vkGetImageMemoryRequirements(dev, image, &req);
	CHECK(vkBindImageMemory(dev, image, memory(req, 0), 0));
	begin();
	barrier(image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
	vkCmdClearColorImage(cb, image, VK_IMAGE_LAYOUT_GENERAL, &colour, 1,
	    &range);
	barrier(image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
	vkCmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_GENERAL, buf, 1,
	    &copy);
	submit();
	ok = look("image", p, 0x44332211, 0) && ok;

	pipe = shader(buf);
	for (i = 0; i < 100 && ok; i++) {
		begin();
		vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
		vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE,
		    layout, 0, 1, &set, 0, NULL);
		vkCmdDispatch(cb, WORDS / 64, 1, 1);
		submit();
	}
	ok = look("shader", p, 7, 3) && ok;
	printf("VULKAN TEST: %s\n", ok ? "passed" : "FAILED");
	return (ok ? 0 : 1);
}
