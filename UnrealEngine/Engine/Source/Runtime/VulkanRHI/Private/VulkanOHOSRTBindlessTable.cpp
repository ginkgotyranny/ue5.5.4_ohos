// Copyright Epic Games, Inc. All Rights Reserved.
// [OHOS-RT PORT] See VulkanOHOSRTBindlessTable.h.

#include "VulkanOHOSRTBindlessTable.h"
#include "VulkanRHIPrivate.h"
#include "VulkanDevice.h"
#include "Misc/ScopeLock.h"

FVulkanOHOSRTBindlessTable* FVulkanOHOSRTBindlessTable::Create(FVulkanDevice& Device)
{
#if VULKAN_SUPPORTS_DESCRIPTOR_INDEXING
	if (!Device.GetOptionalExtensions().HasEXTDescriptorIndexing)
	{
		UE_LOG(LogVulkanRHI, Display, TEXT("[OHOSRT] bindless table not created: descriptor indexing extension/features not enabled on this device"));
		return nullptr;
	}

	// The engine chains the full queried VkPhysicalDeviceDescriptorIndexingFeatures into vkCreateDevice when its four
	// core bits pass, so every bit the driver reports here is enabled. Check the ones this table relies on.
	VkPhysicalDeviceDescriptorIndexingFeatures Indexing;
	ZeroVulkanStruct(Indexing, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES);
	VkPhysicalDeviceFeatures2 Features2;
	ZeroVulkanStruct(Features2, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
	Features2.pNext = &Indexing;
	VulkanRHI::vkGetPhysicalDeviceFeatures2(Device.GetPhysicalHandle(), &Features2);

	const bool bOk = Indexing.runtimeDescriptorArray
		&& Indexing.descriptorBindingPartiallyBound
		&& Indexing.descriptorBindingUpdateUnusedWhilePending
		&& Indexing.descriptorBindingStorageBufferUpdateAfterBind
		&& Indexing.descriptorBindingSampledImageUpdateAfterBind
		&& Indexing.shaderStorageBufferArrayNonUniformIndexing
		&& Indexing.shaderSampledImageArrayNonUniformIndexing;
	UE_LOG(LogVulkanRHI, Display,
		TEXT("[OHOSRT] descriptor indexing: runtimeArray=%d partiallyBound=%d updateUnusedWhilePending=%d ssboUpdateAfterBind=%d sampledImageUpdateAfterBind=%d ssboNonUniform=%d sampledImageNonUniform=%d"),
		Indexing.runtimeDescriptorArray, Indexing.descriptorBindingPartiallyBound, Indexing.descriptorBindingUpdateUnusedWhilePending,
		Indexing.descriptorBindingStorageBufferUpdateAfterBind, Indexing.descriptorBindingSampledImageUpdateAfterBind,
		Indexing.shaderStorageBufferArrayNonUniformIndexing, Indexing.shaderSampledImageArrayNonUniformIndexing);
	if (!bOk)
	{
		UE_LOG(LogVulkanRHI, Warning, TEXT("[OHOSRT] bindless table not created: a required descriptor-indexing feature is missing"));
		return nullptr;
	}

	FVulkanOHOSRTBindlessTable* Table = new FVulkanOHOSRTBindlessTable(Device);
	if (!Table->Init())
	{
		delete Table;
		return nullptr;
	}
	return Table;
#else
	return nullptr;
#endif
}

bool FVulkanOHOSRTBindlessTable::Init()
{
	const VkDevice VkDev = Device.GetInstanceHandle();

	VkDescriptorPoolSize PoolSizes[2];
	PoolSizes[0].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	PoolSizes[0].descriptorCount = MaxSlots;
	PoolSizes[1].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
	PoolSizes[1].descriptorCount = MaxSlots;

	VkDescriptorPoolCreateInfo PoolInfo;
	ZeroVulkanStruct(PoolInfo, VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
	PoolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
	PoolInfo.maxSets = 1;
	PoolInfo.poolSizeCount = 2;
	PoolInfo.pPoolSizes = PoolSizes;
	if (VulkanRHI::vkCreateDescriptorPool(VkDev, &PoolInfo, VULKAN_CPU_ALLOCATOR, &Pool) != VK_SUCCESS)
	{
		UE_LOG(LogVulkanRHI, Warning, TEXT("[OHOSRT] bindless table: vkCreateDescriptorPool failed"));
		Pool = VK_NULL_HANDLE;
		return false;
	}

	VkDescriptorSetLayoutBinding Bindings[2];
	FMemory::Memzero(Bindings);
	Bindings[0].binding = 0;
	Bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	Bindings[0].descriptorCount = MaxSlots;
	Bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	Bindings[1].binding = 1;
	Bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
	Bindings[1].descriptorCount = MaxSlots;
	Bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

	const VkDescriptorBindingFlags BindingFlag = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT
		| VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT
		| VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
	const VkDescriptorBindingFlags BindingFlags[2] = { BindingFlag, BindingFlag };
	VkDescriptorSetLayoutBindingFlagsCreateInfo FlagsInfo;
	ZeroVulkanStruct(FlagsInfo, VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO);
	FlagsInfo.bindingCount = 2;
	FlagsInfo.pBindingFlags = BindingFlags;

	VkDescriptorSetLayoutCreateInfo LayoutInfo;
	ZeroVulkanStruct(LayoutInfo, VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
	LayoutInfo.pNext = &FlagsInfo;
	LayoutInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
	LayoutInfo.bindingCount = 2;
	LayoutInfo.pBindings = Bindings;
	if (VulkanRHI::vkCreateDescriptorSetLayout(VkDev, &LayoutInfo, VULKAN_CPU_ALLOCATOR, &SetLayout) != VK_SUCCESS)
	{
		UE_LOG(LogVulkanRHI, Warning, TEXT("[OHOSRT] bindless table: vkCreateDescriptorSetLayout failed"));
		SetLayout = VK_NULL_HANDLE;
		return false;
	}

	VkDescriptorSetAllocateInfo AllocInfo;
	ZeroVulkanStruct(AllocInfo, VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
	AllocInfo.descriptorPool = Pool;
	AllocInfo.descriptorSetCount = 1;
	AllocInfo.pSetLayouts = &SetLayout;
	if (VulkanRHI::vkAllocateDescriptorSets(VkDev, &AllocInfo, &DescriptorSet) != VK_SUCCESS)
	{
		UE_LOG(LogVulkanRHI, Warning, TEXT("[OHOSRT] bindless table: vkAllocateDescriptorSets failed"));
		DescriptorSet = VK_NULL_HANDLE;
		return false;
	}

	BufferSlots.LastTouch.Reserve(2048);
	ImageSlots.LastTouch.Reserve(2048);
	UE_LOG(LogVulkanRHI, Display, TEXT("[OHOSRT] bindless table created: %u storage-buffer + %u sampled-image slots, set=%p"), MaxSlots, MaxSlots, (void*)DescriptorSet);
	return true;
}

FVulkanOHOSRTBindlessTable::~FVulkanOHOSRTBindlessTable()
{
	const VkDevice VkDev = Device.GetInstanceHandle();
	if (SetLayout != VK_NULL_HANDLE)
	{
		VulkanRHI::vkDestroyDescriptorSetLayout(VkDev, SetLayout, VULKAN_CPU_ALLOCATOR);
	}
	if (Pool != VK_NULL_HANDLE)
	{
		VulkanRHI::vkDestroyDescriptorPool(VkDev, Pool, VULKAN_CPU_ALLOCATOR); // frees DescriptorSet
	}
}

uint32 FVulkanOHOSRTBindlessTable::FSlotPool::Allocate()
{
	uint32 Slot = InvalidSlot;
	if (FreeSlots.Num() > 0)
	{
		Slot = FreeSlots.Pop(EAllowShrinking::No);
	}
	else if (HighWater < MaxSlots)
	{
		Slot = HighWater++;
		LastTouch.SetNumZeroed(HighWater, EAllowShrinking::No);
	}
	return Slot;
}

void FVulkanOHOSRTBindlessTable::FSlotPool::Retire(uint32 Slot, uint64 InGeneration)
{
	LastTouch[Slot] = 0;
	PendingFree.Add(TPair<uint32, uint64>(Slot, InGeneration));
}

void FVulkanOHOSRTBindlessTable::FSlotPool::Sweep(uint64 CurrentGeneration)
{
	for (int32 Index = PendingFree.Num() - 1; Index >= 0; --Index)
	{
		if (PendingFree[Index].Value + SafeGenerationDelta <= CurrentGeneration)
		{
			FreeSlots.Add(PendingFree[Index].Key);
			PendingFree.RemoveAtSwap(Index, 1, EAllowShrinking::No);
		}
	}
}

void FVulkanOHOSRTBindlessTable::BeginUpdate()
{
	FScopeLock ScopeLock(&Lock);
	++Generation;

	// Retire everything that was not registered during the previous generation.
	const uint64 StaleBefore = Generation - 1;
	for (auto It = BufferToSlot.CreateIterator(); It; ++It)
	{
		if (BufferSlots.LastTouch[It.Value()] < StaleBefore)
		{
			BufferSlots.Retire(It.Value(), Generation);
			It.RemoveCurrent();
		}
	}
	for (auto It = ImageToSlot.CreateIterator(); It; ++It)
	{
		if (ImageSlots.LastTouch[It.Value()] < StaleBefore)
		{
			ImageSlots.Retire(It.Value(), Generation);
			It.RemoveCurrent();
		}
	}
	BufferSlots.Sweep(Generation);
	ImageSlots.Sweep(Generation);

	PendingBufferInfos.Reset();
	PendingBufferSlots.Reset();
	PendingImageInfos.Reset();
	PendingImageSlots.Reset();
}

uint32 FVulkanOHOSRTBindlessTable::RegisterBuffer(VkBuffer Buffer, VkDeviceSize Offset, VkDeviceSize Range)
{
	if (Buffer == VK_NULL_HANDLE || Range == 0)
	{
		return InvalidSlot;
	}
	FScopeLock ScopeLock(&Lock);

	const FBufferKey Key{ Buffer, Offset, Range };
	if (const uint32* Found = BufferToSlot.Find(Key))
	{
		BufferSlots.LastTouch[*Found] = Generation;
		return *Found;
	}

	const uint32 Slot = BufferSlots.Allocate();
	if (Slot == InvalidSlot)
	{
		UE_LOG(LogVulkanRHI, Warning, TEXT("[OHOSRT] bindless table full (buffers)"));
		return InvalidSlot;
	}
	BufferSlots.LastTouch[Slot] = Generation;
	BufferToSlot.Add(Key, Slot);

	VkDescriptorBufferInfo& Info = PendingBufferInfos.AddZeroed_GetRef();
	Info.buffer = Buffer;
	Info.offset = Offset;
	Info.range = Range;
	PendingBufferSlots.Add(Slot);
	return Slot;
}

uint32 FVulkanOHOSRTBindlessTable::RegisterImageView(VkImageView ImageView)
{
	if (ImageView == VK_NULL_HANDLE)
	{
		return InvalidSlot;
	}
	FScopeLock ScopeLock(&Lock);

	if (const uint32* Found = ImageToSlot.Find(ImageView))
	{
		ImageSlots.LastTouch[*Found] = Generation;
		return *Found;
	}

	const uint32 Slot = ImageSlots.Allocate();
	if (Slot == InvalidSlot)
	{
		UE_LOG(LogVulkanRHI, Warning, TEXT("[OHOSRT] bindless table full (images)"));
		return InvalidSlot;
	}
	ImageSlots.LastTouch[Slot] = Generation;
	ImageToSlot.Add(ImageView, Slot);

	VkDescriptorImageInfo& Info = PendingImageInfos.AddZeroed_GetRef();
	Info.imageView = ImageView;
	Info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; // default SRV layout of color textures in this RHI
	PendingImageSlots.Add(Slot);
	return Slot;
}

void FVulkanOHOSRTBindlessTable::EndUpdate()
{
	FScopeLock ScopeLock(&Lock);
	const int32 NumWrites = PendingBufferInfos.Num() + PendingImageInfos.Num();
	if (NumWrites == 0)
	{
		return;
	}

	// One vkUpdateDescriptorSets per update: on Maleoon the call count, not the write count, is what costs.
	TArray<VkWriteDescriptorSet, TInlineAllocator<256>> Writes;
	Writes.Reserve(NumWrites);
	for (int32 Index = 0; Index < PendingBufferInfos.Num(); ++Index)
	{
		VkWriteDescriptorSet& Write = Writes.AddZeroed_GetRef();
		Write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		Write.dstSet = DescriptorSet;
		Write.dstBinding = 0;
		Write.dstArrayElement = PendingBufferSlots[Index];
		Write.descriptorCount = 1;
		Write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		Write.pBufferInfo = &PendingBufferInfos[Index];
	}
	for (int32 Index = 0; Index < PendingImageInfos.Num(); ++Index)
	{
		VkWriteDescriptorSet& Write = Writes.AddZeroed_GetRef();
		Write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		Write.dstSet = DescriptorSet;
		Write.dstBinding = 1;
		Write.dstArrayElement = PendingImageSlots[Index];
		Write.descriptorCount = 1;
		Write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
		Write.pImageInfo = &PendingImageInfos[Index];
	}
	VulkanRHI::vkUpdateDescriptorSets(Device.GetInstanceHandle(), (uint32)Writes.Num(), Writes.GetData(), 0, nullptr);

	PendingBufferInfos.Reset();
	PendingBufferSlots.Reset();
	PendingImageInfos.Reset();
	PendingImageSlots.Reset();
}
