#pragma once
#include <d3d12.h>
#include <d3d12shader.h>
#include <dxcapi.h>
#include <wrl/client.h>
#include <vector>
#include <string>
#include <DirectXMath.h>

enum class RTShadowMode {
    Off = 0,
    Hard = 1,
    Soft = 2,
    ShadowMap = 3
};

struct alignas(256) RTShadowCB {
    DirectX::XMFLOAT4X4 invViewProj;     
    DirectX::XMFLOAT4   cameraPos;      
    DirectX::XMFLOAT4   sunDirection;    
    DirectX::XMFLOAT4   params;          
    DirectX::XMFLOAT4   resolution;      
    DirectX::XMFLOAT4   bias;            
    DirectX::XMFLOAT4   sunIntensity;   

    float _pad[24];
};
static_assert(sizeof(RTShadowCB) == 256, "RTShadowCB must be 256 bytes");

class RayTracedShadows {
public:
    static constexpr int kRayCount = 16;   

    RayTracedShadows();
    ~RayTracedShadows();

    bool IsSupported(ID3D12Device* device) const;

    bool Initialize(ID3D12Device* device,
        ID3D12GraphicsCommandList* cmdList,
        UINT width, UINT height);

    bool BuildBLAS(ID3D12GraphicsCommandList* cmdList,
        ID3D12Resource* vertexBuffer,
        UINT vertexCount,
        UINT vertexStride,
        ID3D12Resource* indexBuffer,
        UINT indexCount);


    bool BuildTLAS(ID3D12GraphicsCommandList* cmdList,
        const std::vector<D3D12_RAYTRACING_INSTANCE_DESC>& instances);

    void UpdateParams(const DirectX::XMFLOAT3& sunDirection,
        const DirectX::XMFLOAT3& cameraPos,
        const DirectX::XMMATRIX& invViewProj,
        float sunIntensity,
        float angularRadiusDeg,
        RTShadowMode mode,
        UINT frameIndex);

    void DispatchRays(ID3D12GraphicsCommandList* cmdList);

    void TransitionOutput(ID3D12GraphicsCommandList* cmdList,
        D3D12_RESOURCE_STATES before,
        D3D12_RESOURCE_STATES after);

    ID3D12Resource* GetOutputTexture() const { return m_outputTexture.Get(); }
    D3D12_CPU_DESCRIPTOR_HANDLE GetOutputSRV() const { return m_outputSRVCPU; }
    D3D12_GPU_DESCRIPTOR_HANDLE GetOutputSRVGPU() const { return m_outputSRVGPU; }

    RTShadowMode GetMode() const { return m_mode; }
    void SetMode(RTShadowMode m) { m_mode = m; }

    void Shutdown();

    void SetGBufferHeap(ID3D12DescriptorHeap* heap) { m_gbufferHeap = heap; }
    void SetOutputUavSlot(UINT slot) { m_gbufferUavSlot = slot; }
    UINT GetOutputUavSlot() const { return m_gbufferUavSlot; }

    D3D12_GPU_VIRTUAL_ADDRESS GetBLASAddress(int i) const { return m_blasAddresses[i]; }
    int GetBLASCount() const { return (int)m_blasAddresses.size(); }

private:
    bool m_initialized = false;
    bool m_supported = false;
    RTShadowMode m_mode = RTShadowMode::Off;

    UINT m_width = 0;
    UINT m_height = 0;

    Microsoft::WRL::ComPtr<ID3D12Device5>         m_device5;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList4> m_cmdList4;

    Microsoft::WRL::ComPtr<ID3D12RootSignature>   m_globalRootSig;
    Microsoft::WRL::ComPtr<ID3D12StateObject>     m_rtpso;
    Microsoft::WRL::ComPtr<ID3D12StateObjectProperties> m_rtpsoProps;

    Microsoft::WRL::ComPtr<ID3D12Resource>        m_sbt;
    D3D12_GPU_VIRTUAL_ADDRESS                     m_sbtRayGenVA = 0;
    D3D12_GPU_VIRTUAL_ADDRESS                     m_sbtMissVA = 0;
    D3D12_GPU_VIRTUAL_ADDRESS                     m_sbtHitVA = 0;

    Microsoft::WRL::ComPtr<ID3D12Resource>        m_rtcb;
    void* m_rtcbData = nullptr;

    Microsoft::WRL::ComPtr<ID3D12Resource>        m_outputTexture;
    D3D12_CPU_DESCRIPTOR_HANDLE                   m_outputSRVCPU = {};
    D3D12_GPU_DESCRIPTOR_HANDLE                   m_outputSRVGPU = {};
    D3D12_CPU_DESCRIPTOR_HANDLE                   m_outputUAVCPU = {};
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>  m_outputHeap;    
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap>  m_uavHeap;      
    D3D12_GPU_DESCRIPTOR_HANDLE m_outputUAVGPU = {};

    ID3D12DescriptorHeap* m_gbufferHeap = nullptr;
    UINT m_gbufferUavSlot = 0;

    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> m_blasResources;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> m_blasScratch;
    std::vector<D3D12_GPU_VIRTUAL_ADDRESS>              m_blasAddresses;


    Microsoft::WRL::ComPtr<ID3D12Resource>        m_tlasResource;
    Microsoft::WRL::ComPtr<ID3D12Resource>        m_tlasInstanceBuffer;
    Microsoft::WRL::ComPtr<ID3D12Resource>        m_tlasScratch;
    D3D12_GPU_VIRTUAL_ADDRESS                     m_tlasAddress = 0;

    bool CreateDevice5(ID3D12Device* device);
    bool CreateGlobalRootSignature();
    bool CreateRTPSO();
    bool CreateSBT();
    bool CreateConstantBuffer();
    bool CreateOutputTexture(ID3D12Device* device);

    static bool CompileDXC(const char* source, const wchar_t* entry,
        const wchar_t* target, IDxcBlob** out);
};
