#pragma once

#include "DX12Common.h"
#include <cstdint>

struct MeshData
{
    Microsoft::WRL::ComPtr<ID3D12Resource> VertexBuffer;
    Microsoft::WRL::ComPtr<ID3D12Resource> IndexBuffer;

    D3D12_VERTEX_BUFFER_VIEW VBV{};
    D3D12_INDEX_BUFFER_VIEW  IBV{};

    uint32_t IndexCount = 0;
};

// Builds a cube's CPU vertex/index data and stores it in upload-heap buffers.
bool CreateCubeMesh(ID3D12Device* device, MeshData& outMesh);
// Builds a tessellated sphere using the requested slice and stack counts.
bool CreateSphereMesh(ID3D12Device* device, MeshData& outMesh, uint32_t slices = 24, uint32_t stacks = 16);
// Builds a double-sided unit plane mesh in upload-heap buffers.
bool CreatePlaneMesh(ID3D12Device* device, MeshData& outMesh);
// Builds a capped cylinder using at least the requested number of slices.
bool CreateCylinderMesh(ID3D12Device* device, MeshData& outMesh, uint32_t slices = 24);
// Builds a capsule from two hemispherical sections and a cylindrical body.
bool CreateCapsuleMesh(ID3D12Device* device, MeshData& outMesh, uint32_t slices = 24, uint32_t hemiStacks = 8);
// Builds a torus using major- and minor-ring segment counts.
bool CreateTorusMesh(ID3D12Device* device, MeshData& outMesh, uint32_t majorSegments = 32, uint32_t minorSegments = 16);
// Builds a capped cone using the requested radial slice count.
bool CreateConeMesh(ID3D12Device* device, MeshData& outMesh, uint32_t slices = 24);

// Creates cube buffers in DEFAULT heaps, uploads through the supplied command
// objects, waits on the incremented fence, and returns GPU-owned mesh views.
bool CreateCubeMeshDefaultHeap(
    ID3D12Device* device,
    ID3D12GraphicsCommandList* commandList,
    ID3D12CommandAllocator* commandAllocator,
    ID3D12CommandQueue* queue,
    ID3D12Fence* fence,
    HANDLE fenceEvent,
    UINT64& inOutFenceValue,
    MeshData& outMesh);

// Creates a DEFAULT-heap sphere and synchronously completes its upload.
bool CreateSphereMeshDefaultHeap(
    ID3D12Device* device,
    ID3D12GraphicsCommandList* commandList,
    ID3D12CommandAllocator* commandAllocator,
    ID3D12CommandQueue* queue,
    ID3D12Fence* fence,
    HANDLE fenceEvent,
    UINT64& inOutFenceValue,
    MeshData& outMesh,
    uint32_t slices = 24,
    uint32_t stacks = 16);

// Creates a DEFAULT-heap plane and synchronously completes its upload.
bool CreatePlaneMeshDefaultHeap(
    ID3D12Device* device,
    ID3D12GraphicsCommandList* commandList,
    ID3D12CommandAllocator* commandAllocator,
    ID3D12CommandQueue* queue,
    ID3D12Fence* fence,
    HANDLE fenceEvent,
    UINT64& inOutFenceValue,
    MeshData& outMesh);

// Creates a DEFAULT-heap cylinder and synchronously completes its upload.
bool CreateCylinderMeshDefaultHeap(
    ID3D12Device* device,
    ID3D12GraphicsCommandList* commandList,
    ID3D12CommandAllocator* commandAllocator,
    ID3D12CommandQueue* queue,
    ID3D12Fence* fence,
    HANDLE fenceEvent,
    UINT64& inOutFenceValue,
    MeshData& outMesh,
    uint32_t slices = 24);

// Creates a DEFAULT-heap capsule and synchronously completes its upload.
bool CreateCapsuleMeshDefaultHeap(
    ID3D12Device* device,
    ID3D12GraphicsCommandList* commandList,
    ID3D12CommandAllocator* commandAllocator,
    ID3D12CommandQueue* queue,
    ID3D12Fence* fence,
    HANDLE fenceEvent,
    UINT64& inOutFenceValue,
    MeshData& outMesh,
    uint32_t slices = 24,
    uint32_t hemiStacks = 8);

// Creates a DEFAULT-heap torus and synchronously completes its upload.
bool CreateTorusMeshDefaultHeap(
    ID3D12Device* device,
    ID3D12GraphicsCommandList* commandList,
    ID3D12CommandAllocator* commandAllocator,
    ID3D12CommandQueue* queue,
    ID3D12Fence* fence,
    HANDLE fenceEvent,
    UINT64& inOutFenceValue,
    MeshData& outMesh,
    uint32_t majorSegments = 32,
    uint32_t minorSegments = 16);

// Creates a DEFAULT-heap cone and synchronously completes its upload.
bool CreateConeMeshDefaultHeap(
    ID3D12Device* device,
    ID3D12GraphicsCommandList* commandList,
    ID3D12CommandAllocator* commandAllocator,
    ID3D12CommandQueue* queue,
    ID3D12Fence* fence,
    HANDLE fenceEvent,
    UINT64& inOutFenceValue,
    MeshData& outMesh,
    uint32_t slices = 24);

