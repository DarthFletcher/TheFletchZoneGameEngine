#pragma once

#include "DX12Common.h"

#include <cstdint>

struct DescriptorAllocation
{
    D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
    uint32_t index = 0;

    explicit operator bool() const
    {
        return cpu.ptr != 0 && gpu.ptr != 0;
    }
};

class DescriptorAllocator
{
public:
    bool Initialize(ID3D12Device* device, ID3D12DescriptorHeap* heap, uint32_t firstIndex)
    {
        if (!device || !heap || heap->GetDesc().Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
            (heap->GetDesc().Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) == 0)
        {
            Reset();
            return false;
        }

        device_ = device;
        heap_ = heap;
        descriptorSize_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        firstIndex_ = firstIndex;
        nextIndex_ = firstIndex;
        capacity_ = heap->GetDesc().NumDescriptors;
        return firstIndex_ < capacity_;
    }

    void Reset()
    {
        device_ = nullptr;
        heap_ = nullptr;
        descriptorSize_ = 0;
        firstIndex_ = 0;
        nextIndex_ = 0;
        capacity_ = 0;
    }

    DescriptorAllocation Allocate()
    {
        DescriptorAllocation allocation{};
        if (!device_ || !heap_ || nextIndex_ >= capacity_)
            return allocation;

        const D3D12_CPU_DESCRIPTOR_HANDLE cpuStart = heap_->GetCPUDescriptorHandleForHeapStart();
        const D3D12_GPU_DESCRIPTOR_HANDLE gpuStart = heap_->GetGPUDescriptorHandleForHeapStart();
        allocation.index = nextIndex_++;
        allocation.cpu.ptr = cpuStart.ptr + static_cast<SIZE_T>(allocation.index) * descriptorSize_;
        allocation.gpu.ptr = gpuStart.ptr + static_cast<UINT64>(allocation.index) * descriptorSize_;
        return allocation;
    }

    uint32_t GetFirstIndex() const { return firstIndex_; }
    uint32_t GetNextIndex() const { return nextIndex_; }
    uint32_t GetCapacity() const { return capacity_; }
    uint32_t GetAllocatedCount() const { return nextIndex_ - firstIndex_; }

private:
    ID3D12Device* device_ = nullptr;
    ID3D12DescriptorHeap* heap_ = nullptr;
    UINT descriptorSize_ = 0;
    uint32_t firstIndex_ = 0;
    uint32_t nextIndex_ = 0;
    uint32_t capacity_ = 0;
};
