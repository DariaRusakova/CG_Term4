#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include "../Model/Meshlets.h"
class MeshPipeline {
public:
    bool Initialize(ID3D12Device* device);
    void Upload(ID3D12Device* device, const MeshletData& data);
    bool Ready() const { return m_pso && m_meshlets; }
    void Draw(ID3D12GraphicsCommandList* list, ID3D12Resource* vertices,
              D3D12_GPU_VIRTUAL_ADDRESS constants, D3D12_GPU_DESCRIPTOR_HANDLE texture, bool colors);
private:
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_root;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_pso;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_meshlets, m_vertices, m_triangles;
    UINT m_count = 0;
};
