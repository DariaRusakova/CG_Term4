#pragma once
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <vector>
#include <memory>
#include <directxmath.h>
#include "GBuffer.h"
#include "Light.h"
#include "../Model/Material.h"
#include "Shaders/DeferredLightPass.h"
#include "Projectile.h"
#include "MeshPipeline.h"
#include "../Atmosphere/Atmosphere.h"
#include "../Shadows/RayTracedShadows.h"

class RenderingSystem {
public:
    struct RenderData {
        MeshPipeline* meshPipeline = nullptr;
        bool meshletColors = false;
        ID3D12Resource* vertexBuffer;
        ID3D12Resource* indexBuffer;
        UINT indexCount;
        D3D12_GPU_VIRTUAL_ADDRESS cbvAddress;
        ID3D12DescriptorHeap* modelSrvHeap;
        UINT srvDescriptorSize;
        const uint32_t* materialStartIndex;
        const uint32_t* materialIndexCount;
        UINT numMaterials;
        const Material* materials;
        DirectX::XMFLOAT4X4 viewProj;
        DirectX::XMFLOAT3 cameraPos;

        ID3D12Resource* shadowMapResource = nullptr;
        DirectX::XMFLOAT4X4 lightViewProj[4] = {};
        DirectX::XMFLOAT4   cascadeSplits = {};
        DirectX::XMFLOAT4   lightDirection = {};

        D3D12_GPU_DESCRIPTOR_HANDLE rtShadowSRV = {}; 
        UINT rtShadowMode = 0;                       
    };

    struct alignas(256) LightVisConstants  {
        DirectX::XMFLOAT4X4 viewProj;
        DirectX::XMFLOAT4   lightPos;   
        DirectX::XMFLOAT4   lightColor;  
    };

    RenderingSystem();
    ~RenderingSystem();

    void Initialize(ID3D12Device* device, UINT width, UINT height);
    void Resize(UINT width, UINT height);

    void Render(ID3D12GraphicsCommandList* cmdList,
        ID3D12Resource* depthStencil,
        D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle,
        D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle,
        ID3D12RootSignature* geometryRootSig,
        ID3D12PipelineState* geometryPSO,
        const RenderData* objects,
        UINT objectCount,
        D3D12_GPU_DESCRIPTOR_HANDLE rtShadowSRV,
        UINT rtShadowMode,
        RayTracedShadows* rtShadows = nullptr);

    void AddLight(const Light& light);
    void ClearLights();

    static constexpr UINT kMaxProjectiles = 16;  

    bool SpawnProjectile(const DirectX::XMFLOAT3& origin,
        const DirectX::XMFLOAT3& dir,
        const DirectX::XMFLOAT4& color = { 1.0f, 0.6f, 0.2f, 1.0f },
        float speed = 20.0f,
        float radius = 0.5f,
        float intensity = 25.0f,
        float range = 10.0f,
        float lifetime = 3.0f);

    void SetGlobalIntensity(float intensity) { m_globalIntensity = intensity; }
    bool IsIBLReady() const { return m_iblReady; }

    void Update(float deltaTime);
    void CreateIBLResources(ID3D12Device* device, ID3D12GraphicsCommandList* cmdList);

    ID3D12Resource* GetLightingColorResource() const {
        return m_lightingColor.Get();
    }
    D3D12_CPU_DESCRIPTOR_HANDLE GetLightingColorSRV() const {
        return m_lightingSRVCPU;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE GetLightingColorGPUSRV() const {
        return m_lightingSRVGPU;
    }
    void BlitToBackBuffer(ID3D12GraphicsCommandList* cmdList,
        D3D12_CPU_DESCRIPTOR_HANDLE backBufferRTV,
        D3D12_GPU_DESCRIPTOR_HANDLE sourceSRVGPU);

    void EnsureHistorySRVs(ID3D12Device* device,
        ID3D12Resource* const* history, int count);

    D3D12_GPU_DESCRIPTOR_HANDLE GetLightingColorSRVGPUHandle() const {
        return m_lightingSRVGPU;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE GetGbufferSrvHeapGPUStart() const {
        return m_gbufferSrvHeap->GetGPUDescriptorHandleForHeapStart();
    }
    ID3D12DescriptorHeap* GetGbufferSrvHeap() const {
        return m_gbufferSrvHeap.Get();
    }

    void EnsureVelocitySRV(ID3D12Device* device, ID3D12Resource* velocityResource);
    D3D12_GPU_DESCRIPTOR_HANDLE GetVelocitySRVGPU() const { return m_velocitySRVGPU; }

    void EnsureRtShadowUav(ID3D12Device* device, ID3D12Resource* rtShadowResource);
    void EnsureRtShadowSrv(ID3D12Device* device, ID3D12Resource* rtShadowResource);
    D3D12_GPU_DESCRIPTOR_HANDLE GetRtShadowSrvGpuHandle() const;
    UINT GetRtShadowUavSlot() const { return kRtShadowUavSlot; }
    UINT GetRtShadowSrvSlot() const { return kRtShadowSrvSlot; }

    void SetAtmosphereParams(const AtmosphereParams& p,
        const DirectX::XMMATRIX& viewProjNoJitter,
        const DirectX::XMFLOAT3& cameraPos);

private:
    void CreateLightBuffers(ID3D12Device* device);
    void CreateFullscreenQuad(ID3D12Device* device);
    void CreateLightingPassPipeline(ID3D12Device* device);
    void CreateLightVisPipeline(ID3D12Device* device); 

    void RenderLightGizmos(ID3D12GraphicsCommandList* cmdList,
        D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle,
        const DirectX::XMFLOAT4X4& viewProj);

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_lightVisRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_lightVisPSO;
    Microsoft::WRL::ComPtr<ID3D12Resource>      m_lightVisCB;
    void* m_lightVisCBData = nullptr;

    void* m_lightCBData = nullptr;

    float m_globalIntensity = 1.0f;
    std::vector<float> m_originalIntensities;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_lightingRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_lightingPSO;
    Microsoft::WRL::ComPtr<ID3D12Resource>      m_fullscreenVB;
    Microsoft::WRL::ComPtr<ID3D12Resource>      m_lightConstantBuffer;

    D3D12_VERTEX_BUFFER_VIEW m_fullscreenVBView;

    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_gbufferSrvHeap;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_gbufferRtvHeap;
    Microsoft::WRL::ComPtr<ID3D12Device> m_device;

    std::unique_ptr<GBuffer> m_gbuffer;
    std::vector<Light> m_lights;

    UINT m_width = 0;
    UINT m_height = 0;

    struct LightDataGPU {
        DirectX::XMFLOAT4 position_type;
        DirectX::XMFLOAT4 direction;
        DirectX::XMFLOAT4 color_intensity;
        DirectX::XMFLOAT4 range_spotAngle;
    };

    struct LightBufferGPU {
        LightDataGPU lights[16];
        UINT   lightCount;
        float  padding[3];
        DirectX::XMFLOAT4 cameraPos;
        DirectX::XMFLOAT4X4 lightViewProj[4];
        DirectX::XMFLOAT4 cascadeSplits;
        DirectX::XMFLOAT4 lightDirection;
    };

    void RebuildLightsFromProjectiles();

    Projectile m_projectiles[kMaxProjectiles] = {};
    std::vector<Light> m_staticLights;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_irradianceMap;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_prefilteredMap;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_brdfLUT;

    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> m_iblUploadBuffers;
    std::vector<std::unique_ptr<uint8_t[]>> m_iblDdsData;
    UINT m_srvDescriptorSize = 0;
    bool m_iblReady = false;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_shadowMapSRVResource; 
    UINT m_shadowSrvSlot = 0; 

    void EnsureShadowSRV(ID3D12Device* device, ID3D12Resource* shadowResource);

    void CreateLightingColorTarget(ID3D12Device* device, UINT width, UINT height);

    Microsoft::WRL::ComPtr<ID3D12Resource> m_lightingColor;
    D3D12_CPU_DESCRIPTOR_HANDLE m_lightingSRVCPU = {};
    D3D12_GPU_DESCRIPTOR_HANDLE m_lightingSRVGPU = {};
    D3D12_CPU_DESCRIPTOR_HANDLE m_lightingRTV = {};
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_lightingRTVHeap;

    void CreateBlitPipeline(ID3D12Device* device);

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_blitRootSig;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_blitPSO;

    static constexpr int kHistorySRVCount = 10;
    static constexpr UINT kRtShadowUavSlot = 21;
    static constexpr UINT kRtShadowSrvSlot = 22;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_historySRVResource[kHistorySRVCount];
    bool m_historySRVCreated[kHistorySRVCount] = {};

    Microsoft::WRL::ComPtr<ID3D12Resource> m_velocitySRVResource;
    D3D12_GPU_DESCRIPTOR_HANDLE m_velocitySRVGPU = {};

    Microsoft::WRL::ComPtr<ID3D12Resource> m_atmosphereCB;
    void* m_atmosphereCBData = nullptr;         
    UINT  m_atmosphereFrameCounter = 0;
    AtmosphereParams m_atmosphereParams;
    void CreateAtmosphereBuffer(ID3D12Device* device);

    D3D12_GPU_DESCRIPTOR_HANDLE m_rtShadowSRV = {};
    UINT m_rtShadowMode = 0;

};
