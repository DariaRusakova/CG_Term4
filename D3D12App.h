#pragma once
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <vector>
#include <string>
#include "Model/Vertex.h"
#include "Model/Material.h"
#include "Texture/TextureLoader.h"
#include "Camera/Camera.h"
#include "Rendering/RenderingSystem.h"
#include "Shaders/DeferredGeometryPass.h"
#include "Shaders/DeferredLightPass.h"
#include "Terrain/AABB.h"
#include "Terrain/Frustum.h"
#include "Terrain/TerrainConfig.h"
#include "Terrain/QuadNode.h"
#include "Shadows/ShadowMap.h"
#include "Shadows/TAA.h"
#include "Atmosphere/Atmosphere.h"
#include "Shadows/RayTracedShadows.h"

struct alignas(256) SceneConstantBuffer {
    DirectX::XMFLOAT4X4 worldViewProj;      
    DirectX::XMFLOAT4X4 world;              
    DirectX::XMFLOAT4X4 prevWorldViewProj; 
    DirectX::XMFLOAT2 textureScale;        
    DirectX::XMFLOAT2 textureOffset;        
    DirectX::XMFLOAT4 materialFactor;       
    DirectX::XMFLOAT4 terrainAnim;          
    DirectX::XMFLOAT2 invResolution;        
    float padding[2];                      
};
static_assert(sizeof(SceneConstantBuffer) == 256, "CB size mismatch");
struct SceneObject {
    std::vector<Vertex>   vertices;
    std::vector<uint32_t> indices;
    std::vector<Material> materials;
    std::vector<uint32_t> materialStartIndex;
    std::vector<uint32_t> materialIndexCount;

    Microsoft::WRL::ComPtr<ID3D12Resource> vertexBuffer;
    Microsoft::WRL::ComPtr<ID3D12Resource> indexBuffer;

    Microsoft::WRL::ComPtr<ID3D12Resource> vbUpload;
    Microsoft::WRL::ComPtr<ID3D12Resource> ibUpload;

    D3D12_VERTEX_BUFFER_VIEW vbv{};
    D3D12_INDEX_BUFFER_VIEW  ibv{};
    UINT indexCount = 0;

    DirectX::XMFLOAT4X4 world = { /* ... */ };
    AABB bounds;
    bool hasTextures = false;
};

struct MaterialPaths {
    std::string albedo;
    std::string normal;
    std::string roughness;
    std::string metallic;
    std::string ao;
};

struct TerrainTileData {
    std::vector<float> heights;
    int width = 0;
    int height = 0;
};

class D3D12App {
public:
    D3D12App();
    ~D3D12App();

    bool Initialize(HWND hwnd);
    void RenderFrame();
    void Shutdown();
    UINT GetSRVDescriptorSize() const { return m_srvDescriptorSize; }

    void OnMouseWheel(int delta);
    void OnMouseDown(int x, int y);
    void OnMouseUp();
    void OnMouseMove(int x, int y);
    void OnKeyDown(WPARAM wParam);
    void OnKeyUp(WPARAM wParam);
    void ResetCamera();
    float m_shootCooldown = 0.0f;

    void ToggleTAA();        
    bool IsTAAEnabled() const;

    void ToggleTerrainAnim();
    bool IsTerrainAnimEnabled() const { return m_terrainAnimEnabled; }
    float GetTotalTime() const { return m_totalTime; }

    void ToggleSuperSampling();
    bool IsSuperSamplingEnabled() const;

    RTShadowMode GetRTShadowMode() const { return m_rtMode; }

private:
    static constexpr uint32_t kFrameCount = 2;
    static constexpr uint32_t kWidth = 1024;
    static constexpr uint32_t kHeight = 768;

    bool m_keyW = false;
    bool m_keyS = false;
    bool m_keyA = false;
    bool m_keyD = false;
    bool m_keyQ = false;
    bool m_keyE = false;
    bool m_keyR = false;     
    bool m_prevKeyR = false;

    bool m_keyZ = false;
    bool m_keyX = false;
    bool m_keyC = false;
    bool m_keyV = false;

    bool m_keyN = false;
    bool m_keyM = false;
    bool m_keyB = false;
    bool m_prevKeyN = false;
    bool m_prevKeyM = false;
    bool m_prevKeyB = false;

    AtmosphereParams m_atmosphereParams;
    float m_sunYaw = 0.5f;
    float m_sunPitch = 0.4f;

    void ApplyAtmospherePreset(bool dirty);
    void UpdateSunFromYawPitch();

    void EnableDebugLayer();
    void CreateDevice();
    void CreateCommandObjects();
    void CreateSwapChain(HWND hwnd);
    void CreateDescriptorHeaps();
    void CreateDepthStencil();
    void CreateSRVHeap();
    void CreateConstantBuffers();
    void UpdateConstantBuffer(uint32_t bufferIndex);
    void DebugPrintMaterialMapping();

    void WaitForGpu();
    void WaitForPreviousFrame();
    void SignalFrame();

    void CreateGeometryPassRootSignature();
    void CreateGeometryPassPipelineState();

    bool LoadSceneObject(const std::string& objPath,
        const std::string& basePath,
        const DirectX::XMFLOAT4X4& world,
        SceneObject& outObject,
        const MaterialPaths& paths);

    void CreateMeshBuffers(SceneObject& obj);

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_geometryRootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_geometryPSO;

    std::unique_ptr<RenderingSystem> m_renderingSystem;
    MeshPipeline m_meshPipeline;
    UINT m_meshObject = UINT_MAX;
    bool m_meshletColors = false;
    bool m_meshColorKeyDown = false;

    Microsoft::WRL::ComPtr<ID3D12Device> m_device;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> m_commandQueue;
    Microsoft::WRL::ComPtr<IDXGISwapChain3> m_swapChain;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_renderTargets[kFrameCount];
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_rtvHeap;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_depthStencil;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_dsvHeap;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> m_commandAllocators[kFrameCount];
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> m_commandList;
    Microsoft::WRL::ComPtr<ID3D12Fence> m_fence;
    HANDLE   m_fenceEvent = nullptr;
    uint64_t m_fenceValue = 0;
    uint32_t m_frameIndex = 0;

    uint32_t m_rtvDescriptorSize = 0;
    uint32_t m_srvDescriptorSize = 0;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_rootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_pipelineState;

    static constexpr UINT kMaxObjects = 64;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_constantBuffer[kFrameCount][kMaxObjects];
    void* m_cbvDataBegin[kFrameCount][kMaxObjects] = {};

    std::vector<Texture> m_textures;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_srvHeap;
    UINT m_srvHeapCapacity = 0;
    UINT m_srvHeapUsed = 0;

    int m_defaultWhiteTexIndex = -1;  
    int m_defaultBlackTexIndex = -1;  

    std::vector<SceneObject> m_objects; 

    Camera m_camera;

    bool  m_mousePressed = false;
    POINT m_lastMousePos = {};

    float m_lightIntensity = 1.0f;
    float m_lightIntensityStep = 0.1f;
    float m_textureAnimTime = 0.0f;

    D3D12_VIEWPORT m_viewport;
    D3D12_RECT     m_scissorRect;

    TerrainConfig m_terrainConfig;

    std::vector<std::vector<TerrainTileData>> m_terrainHeightmaps;
    float m_terrainHeightMin = 0.0f;
    float m_terrainHeightMax = 1.0f;
    bool LoadAllHeightmaps();
    SceneObject CreateTerrainTileFromHeightmap(
        const std::vector<float>& heightmap,
        int heightmapWidth, int heightmapHeight,
        int gridRes,            
        float worldSize,      
        float heightMin, float heightMax,
        float heightScale);       

    int LoadMaterialBlock(const MaterialPaths& paths,
        int& outAlbedo, int& outRoughness,
        int& outMetallic, int& outAO, int& outNormal);

    void UpdateObjectBounds(SceneObject& obj);
    Frustum m_frustum;
    HWND m_hwnd = nullptr;

    float SampleHeightWorld(float wx, float wz) const;

    SceneObject CreateTerrainMesh(
        int tilesStartX, int tilesStartY,
        int tilesPerSide,
        int gridRes,
        float nodeWorldSize,
        float worldOriginX, float worldOriginZ);

    int m_defaultWhiteSrv = -1;
    int m_defaultBlackSrv = -1;
    int m_defaultBlockSrv = -1;
    int m_terrainAlbedoSrv = -1;
    int m_terrainBlockSrv = -1;

    QuadNode* m_quadRoot = nullptr;

    QuadNode* BuildQuadTree(int tilesStartX, int tilesStartY, int tilesPerSide, int level);
    void      DestroyQuadTree(QuadNode* node);
    void      CollectVisibleNodes(QuadNode* node,
        std::vector<int>& outMeshIndices);

    void TraverseQuadTree(QuadNode* node,
        const Frustum& frustum,
        const DirectX::XMFLOAT3& cameraPos,
        std::vector<int>& outMeshIndices,
        UINT& outCulledCount,
        UINT& outVisibleCount);

    UINT m_terrainMeshCount = 0;

    std::unique_ptr<ShadowMapSystem> m_shadowMap;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_shadowRootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_shadowPSO;


    std::unique_ptr<RayTracedShadows> m_rtShadows;
    RTShadowMode m_rtMode = RTShadowMode::ShadowMap;
    float m_sunAngularRadiusDeg = 2.0f;
    Microsoft::WRL::ComPtr<ID3D12Device5> m_device5;
    std::vector<int> m_rtBlasByObject;
    std::vector<D3D12_RAYTRACING_INSTANCE_DESC> m_rtPreviousInstances;
    UINT m_rtSampleIndex = 0;
    void UpdateRTScene();
    void CollectShadowNodes(QuadNode* node, const DirectX::XMFLOAT3& cameraPos,
        std::vector<int>& indices);

    void CreateShadowPassRootSignature();
    void CreateShadowPassPipelineState();
    void RenderShadowPass(ID3D12GraphicsCommandList* cmdList);
    void TransitionShadowMap(ID3D12GraphicsCommandList* cmdList,
        D3D12_RESOURCE_STATES before,
        D3D12_RESOURCE_STATES after);

    DirectX::XMFLOAT3 m_sunDirection = { 0.3f, -0.8f, 0.5f };

    std::unique_ptr<TAASystem> m_taa;
    DirectX::XMFLOAT4X4 m_prevViewProj;
    DirectX::XMFLOAT3   m_prevCameraPos = { 0.0f, 0.0f, 0.0f };
    bool                m_hasPrevFrame = false;

    float m_totalTime = 0.0f;
    bool  m_terrainAnimEnabled = false;

};
