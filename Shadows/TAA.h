#pragma once
#include <d3d12.h>
#include <DirectXMath.h>
#include <wrl.h>

class TAASystem {
public:
    static constexpr int kJitterCount = 8;
    static constexpr int kHistoryCount = 10;
    static constexpr int kMaxAccumSamples = 10;

    struct alignas(256) TAACB {
        DirectX::XMFLOAT4X4 invViewProj;
        DirectX::XMFLOAT4X4 prevViewProj;
        DirectX::XMFLOAT4   cameraPos;
        DirectX::XMFLOAT4   prevCameraPos;
        DirectX::XMFLOAT2   resolution;
        DirectX::XMFLOAT2   invResolution;
        float               blendFactor;     
        int                 historyValid;
        int                 superSampling;    
        int                 accumReadCount;   
        int                 accumSkipIndex; 
        int                 lastReadIndex;  
        float               _pad[3];
    };
    static_assert(sizeof(TAACB) % 256 == 0, "TAACB must be 256-aligned");

    TAASystem() = default;
    ~TAASystem() = default;

    void Initialize(ID3D12Device* device, UINT width, UINT height);
    void Release();

    DirectX::XMFLOAT2 GetJitterOffset(UINT frameIndex);

    void SetEnabled(bool e);
    bool IsEnabled() const { return m_enabled; }

    void InvalidateHistory();
    bool IsHistoryValid() const { return m_historyValid; }
    void MarkHistoryValid() { m_historyValid = true; }

    void SetSuperSamplingEnabled(bool e);
    bool IsSuperSamplingEnabled() const { return m_superSamplingEnabled; }
    int  GetAccumSampleCount() const { return m_accumSampleCount; }

    ID3D12Resource* GetHistoryResource(int idx) const {
        return m_historyColor[idx % kHistoryCount].Get();
    }

    D3D12_GPU_DESCRIPTOR_HANDLE GetHistorySRVGPU(int idx) const {
        return m_historySRVGPU[idx % kHistoryCount];
    }

    int GetCurrentHistoryIndex() const { return m_historyWriteIndex; }

    ID3D12Resource* GetConstantBuffer() const { return m_cbResource.Get(); }
    TAACB* GetCBData() { return &m_cbData; }
    void   UploadCB();

    void SavePrevFrame(const DirectX::XMFLOAT4X4& viewProjNoJitter,
        const DirectX::XMFLOAT3& cameraPos);

    void Resolve(ID3D12GraphicsCommandList* cmdList,
        ID3D12DescriptorHeap* srvHeap,
        D3D12_GPU_DESCRIPTOR_HANDLE currentColorSRV,
        D3D12_GPU_DESCRIPTOR_HANDLE velocitySRV);

    void SetHistorySRVSlots(const D3D12_GPU_DESCRIPTOR_HANDLE* slots, int count) {
        int n = (count < kHistoryCount) ? count : kHistoryCount;
        for (int i = 0; i < n; ++i) m_historySRVGPU[i] = slots[i];
    }

private:
    Microsoft::WRL::ComPtr<ID3D12Resource> m_historyColor[kHistoryCount];
    Microsoft::WRL::ComPtr<ID3D12Resource> m_cbResource;
    void* m_cbDataBegin = nullptr;

    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_historyRtvHeap;
    D3D12_CPU_DESCRIPTOR_HANDLE m_historyRTV[kHistoryCount] = {};

    D3D12_GPU_DESCRIPTOR_HANDLE m_historySRVGPU[kHistoryCount] = {};

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_resolveRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_resolvePSO;

    DirectX::XMFLOAT2 m_jitterSequence[kJitterCount];

    UINT m_jitterIndex = 0;
    UINT m_historyWriteIndex = 0;   
    UINT m_width = 0;
    UINT m_height = 0;

    bool m_enabled = false;
    bool m_historyValid = false;
    bool m_superSamplingEnabled = false;

    int m_accumSampleCount = 0;

    TAACB m_cbData = {};

    void BuildJitterSequence();
    void CreateHistoryTextures(ID3D12Device* device, UINT width, UINT height);
    void CreateHistoryRTVs(ID3D12Device* device);
    void CreateConstantBuffer(ID3D12Device* device);
    void CreateResolvePipeline(ID3D12Device* device);
};