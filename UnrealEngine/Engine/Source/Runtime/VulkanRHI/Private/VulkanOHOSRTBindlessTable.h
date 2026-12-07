// Copyright Epic Games, Inc. All Rights Reserved.
// [OHOS-RT PORT] Per-shader "set 1" bindless table for OpenHarmony ray-traced reflection shading.
//
// Port of FVulkanBindlessBufferTable from the UE 4.26 OHOSRT port (OHOSRT_XEG_Integration_2026-11-03). Independent of
// UE's own descriptor-buffer bindless (which is all-or-nothing per platform): one UPDATE_AFTER_BIND descriptor set with
//   binding 0: storage buffers  (shader: [[vk::binding(0, 1)]] ByteAddressBuffer OHOSRTBindlessBuffers[])
//   binding 1: sampled images   (shader: [[vk::binding(1, 1)]] Texture2D         OHOSRTBindlessTextures[])
// The shader compiler moves those two arrays to set 1 and flags the shader header; such compute pipelines get this
// set's layout appended to their pipeline layout and the set bound at index 1 on dispatch.
//
// Slot lifetime (same model as the 4.26 port and UE5's own bindless manager): a slot is bound 1:1 to a resource for as
// long as the resource keeps being registered; one that was not registered during a generation is retired and only
// reused SafeGenerationDelta generations later, so the GPU never reads a slot the host is rewriting.
// Usage per update: BeginUpdate(); Register*() for every resource; EndUpdate() (one vkUpdateDescriptorSets).
// All entry points take a lock; they are called from the rendering thread.

#pragma once

#include "VulkanThirdParty.h"
#include "Containers/Map.h"
#include "HAL/CriticalSection.h"

class FVulkanDevice;

class FVulkanOHOSRTBindlessTable
{
public:
	static constexpr uint32 MaxSlots = 65536;
	static constexpr uint64 SafeGenerationDelta = 8;
	static constexpr uint32 InvalidSlot = 0xFFFFFFFFu;

	/** Creates the table if the device enabled the descriptor-indexing features it needs; returns nullptr otherwise. */
	static FVulkanOHOSRTBindlessTable* Create(FVulkanDevice& Device);
	~FVulkanOHOSRTBindlessTable();

	VkDescriptorSetLayout GetSetLayout() const { return SetLayout; }
	VkDescriptorSet GetDescriptorSet() const { return DescriptorSet; }

	void BeginUpdate();
	uint32 RegisterBuffer(VkBuffer Buffer, VkDeviceSize Offset, VkDeviceSize Range);
	uint32 RegisterImageView(VkImageView ImageView);
	void EndUpdate();

private:
	explicit FVulkanOHOSRTBindlessTable(FVulkanDevice& InDevice) : Device(InDevice) {}
	bool Init();

	struct FBufferKey
	{
		VkBuffer Buffer = VK_NULL_HANDLE;
		VkDeviceSize Offset = 0;
		VkDeviceSize Range = 0;
		bool operator==(const FBufferKey& Other) const { return Buffer == Other.Buffer && Offset == Other.Offset && Range == Other.Range; }
		friend uint32 GetTypeHash(const FBufferKey& Key)
		{
			return HashCombine(HashCombine(::GetTypeHash((uint64)Key.Buffer), ::GetTypeHash((uint64)Key.Offset)), ::GetTypeHash((uint64)Key.Range));
		}
	};

	struct FSlotPool
	{
		uint32 HighWater = 0;
		TArray<uint32> FreeSlots;
		TArray<TPair<uint32, uint64>> PendingFree; // slot, retire generation
		TArray<uint64> LastTouch;                   // per slot, generation of the last registration; 0 = unused

		uint32 Allocate();
		void Retire(uint32 Slot, uint64 Generation);
		void Sweep(uint64 CurrentGeneration);
	};

	FVulkanDevice& Device;
	VkDescriptorPool Pool = VK_NULL_HANDLE;
	VkDescriptorSetLayout SetLayout = VK_NULL_HANDLE;
	VkDescriptorSet DescriptorSet = VK_NULL_HANDLE;

	FCriticalSection Lock;
	uint64 Generation = 0;

	TMap<FBufferKey, uint32> BufferToSlot;
	TMap<VkImageView, uint32> ImageToSlot;
	FSlotPool BufferSlots;
	FSlotPool ImageSlots;

	TArray<VkDescriptorBufferInfo> PendingBufferInfos;
	TArray<uint32> PendingBufferSlots;
	TArray<VkDescriptorImageInfo> PendingImageInfos;
	TArray<uint32> PendingImageSlots;
};
