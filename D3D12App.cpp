#include "D3D12App.h"
#include "Model/ModelLoader.h"
#include "Texture/TextureLoader.h"
#include "Shaders/Shaders.h"
#include "Camera/Camera.h"
#include "libs/d3dx12.h"
#include <d3dcompiler.h>
#include <cstdio>
#include <algorithm>
#include <fstream>
#include <stdexcept>
#include <windows.h>
#include "Terrain/TerrainLoader.h"

using namespace DirectX;
using Microsoft::WRL::ComPtr;

inline void ThrowIfFailed(HRESULT hr, const char* errorMsg = "") {
    if (FAILED(hr)) {
        char buffer[512];
        sprintf_s(buffer, "HRESULT 0x%08X: %s\n", hr, errorMsg);
        OutputDebugStringA(buffer);
        throw std::runtime_error(buffer);
    }
}

D3D12App::D3D12App() {
    m_fenceEvent = nullptr;
}

D3D12App::~D3D12App() {
    OutputDebugStringA("[App] destroying\n");
    Shutdown();
}

void D3D12App::Shutdown() {
    OutputDebugStringA("[Shutdown] entering\n");

    WaitForGpu();

    if (m_taa) {
        m_taa->Release();
        m_taa.reset();
    }

    if (m_quadRoot) {
        DestroyQuadTree(m_quadRoot);
        m_quadRoot = nullptr;
        m_terrainMeshCount = 0;
    }

    if (m_fenceEvent) CloseHandle(m_fenceEvent);

    for (uint32_t f = 0; f < kFrameCount; ++f) {
        for (UINT o = 0; o < kMaxObjects; ++o) {
            if (m_constantBuffer[f][o] && m_cbvDataBegin[f][o]) {
                m_constantBuffer[f][o]->Unmap(0, nullptr);
                m_cbvDataBegin[f][o] = nullptr;
            }
        }
    }
}

static int RegisterTexture(ID3D12Device* device,
    ID3D12DescriptorHeap* heap,
    UINT& used,
    UINT capacity,
    UINT descriptorSize,
    const Texture& tex)
{
    if (used >= capacity) return -1;

    D3D12_CPU_DESCRIPTOR_HANDLE handle = heap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += (UINT64)used * descriptorSize;

    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = tex.format;
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Texture2D.MipLevels = 1;

    device->CreateShaderResourceView(tex.resource.Get(), &srvDesc, handle);
    return (int)used++;
}

static SceneObject CreateUVSphere(float radius, int segments, int rings) {
    SceneObject sphere;

    for (int y = 0; y <= rings; ++y) {
        float v = (float)y / rings;
        float phi = v * XM_PI; 

        for (int x = 0; x <= segments; ++x) {
            float u = (float)x / segments;
            float theta = u * XM_2PI;  

            float px = radius * sinf(phi) * cosf(theta);
            float py = radius * cosf(phi);
            float pz = radius * sinf(phi) * sinf(theta);

            Vertex vtx;
            vtx.position = XMFLOAT3(px, py, pz);
            vtx.normal = XMFLOAT3(px / radius, py / radius, pz / radius);
            vtx.texcoord = XMFLOAT2(u, v);
            sphere.vertices.push_back(vtx);
        }
    }

    for (int y = 0; y < rings; ++y) {
        for (int x = 0; x < segments; ++x) {
            uint32_t a = y * (segments + 1) + x;
            uint32_t b = a + segments + 1;

            sphere.indices.push_back(a);
            sphere.indices.push_back(a + 1);
            sphere.indices.push_back(b);

            sphere.indices.push_back(a + 1);
            sphere.indices.push_back(b + 1);
            sphere.indices.push_back(b);
        }
    }

    Material mat;
    mat.name = "sphere";
    sphere.materials.push_back(mat);
    sphere.materialStartIndex.push_back(0);
    sphere.materialIndexCount.push_back((uint32_t)sphere.indices.size());
    sphere.indexCount = (uint32_t)sphere.indices.size();
    sphere.hasTextures = false;

    return sphere;
}



void D3D12App::EnableDebugLayer() {
#ifdef _DEBUG
    ComPtr<ID3D12Debug> debugController;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debugController)))) {
        debugController->EnableDebugLayer();
        OutputDebugStringA("Debug layer enabled\n");
    }
#endif
}

void D3D12App::CreateDevice() {
    ComPtr<IDXGIFactory4> factory;
    ThrowIfFailed(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");

    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;

        if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&m_device)))) {
            OutputDebugStringA("Device created\n");

            if (FAILED(m_device->QueryInterface(IID_PPV_ARGS(&m_device5)))) {
                OutputDebugStringA("[DXR] ID3D12Device5 not available\n");
            }

            return;
        }
    }
    throw std::runtime_error("No suitable GPU found");
}

void D3D12App::CreateCommandObjects() {
    D3D12_COMMAND_QUEUE_DESC queueDesc = {};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ThrowIfFailed(m_device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&m_commandQueue)), "Create command queue");

    for (uint32_t i = 0; i < kFrameCount; ++i) {
        ThrowIfFailed(m_device->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT,
            IID_PPV_ARGS(&m_commandAllocators[i])), "Create allocator");
    }

    ThrowIfFailed(m_device->CreateCommandList(
        0, D3D12_COMMAND_LIST_TYPE_DIRECT,
        m_commandAllocators[0].Get(), nullptr,
        IID_PPV_ARGS(&m_commandList)), "Create command list");

    m_commandList->Close();

    ThrowIfFailed(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)), "Create fence");
    m_fenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
}

void D3D12App::CreateSwapChain(HWND hwnd) {
    ComPtr<IDXGIFactory4> factory;
    ThrowIfFailed(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory");

    DXGI_SWAP_CHAIN_DESC1 swapChainDesc = {};
    swapChainDesc.BufferCount = kFrameCount;
    swapChainDesc.Width = kWidth;
    swapChainDesc.Height = kHeight;
    swapChainDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapChainDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    swapChainDesc.SampleDesc.Count = 1;

    ComPtr<IDXGISwapChain1> swapChain;
    ThrowIfFailed(factory->CreateSwapChainForHwnd(
        m_commandQueue.Get(), hwnd, &swapChainDesc,
        nullptr, nullptr, &swapChain), "CreateSwapChainForHwnd");

    ThrowIfFailed(swapChain.As(&m_swapChain), "QueryInterface swapchain");
}

void D3D12App::CreateDescriptorHeaps() {
    D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc = {};
    rtvHeapDesc.NumDescriptors = kFrameCount;
    rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    ThrowIfFailed(m_device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&m_rtvHeap)), "Create RTV heap");

    m_rtvDescriptorSize = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    for (uint32_t i = 0; i < kFrameCount; ++i) {
        ThrowIfFailed(m_swapChain->GetBuffer(i, IID_PPV_ARGS(&m_renderTargets[i])), "Get swapchain buffer");
        m_device->CreateRenderTargetView(m_renderTargets[i].Get(), nullptr, rtvHandle);
        rtvHandle.ptr += m_rtvDescriptorSize;
    }
}

void D3D12App::CreateDepthStencil() {
    D3D12_RESOURCE_DESC depthDesc = {};
    depthDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    depthDesc.Width = kWidth;
    depthDesc.Height = kHeight;
    depthDesc.DepthOrArraySize = 1;
    depthDesc.MipLevels = 1;
    depthDesc.Format = DXGI_FORMAT_D32_FLOAT;
    depthDesc.SampleDesc.Count = 1;
    depthDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

    D3D12_CLEAR_VALUE clearValue = {};
    clearValue.Format = DXGI_FORMAT_D32_FLOAT;
    clearValue.DepthStencil.Depth = 1.0f;

    D3D12_HEAP_PROPERTIES heapProps = {};
    heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;

    ThrowIfFailed(m_device->CreateCommittedResource(
        &heapProps, D3D12_HEAP_FLAG_NONE, &depthDesc,
        D3D12_RESOURCE_STATE_DEPTH_WRITE, &clearValue,
        IID_PPV_ARGS(&m_depthStencil)), "Create depth stencil");

    D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc = {};
    dsvHeapDesc.NumDescriptors = 1;
    dsvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    ThrowIfFailed(m_device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&m_dsvHeap)), "Create DSV heap");

    m_device->CreateDepthStencilView(m_depthStencil.Get(), nullptr,
        m_dsvHeap->GetCPUDescriptorHandleForHeapStart());
}

void D3D12App::CreateSRVHeap() {
    m_srvHeapCapacity = 256;

    D3D12_DESCRIPTOR_HEAP_DESC srvHeapDesc = {};
    srvHeapDesc.NumDescriptors = m_srvHeapCapacity;
    srvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srvHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;

    ThrowIfFailed(m_device->CreateDescriptorHeap(&srvHeapDesc, IID_PPV_ARGS(&m_srvHeap)),
        "Create SRV heap");

    m_srvDescriptorSize = m_device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    m_srvHeapUsed = 0;
}

void D3D12App::CreateConstantBuffers() {
    for (uint32_t f = 0; f < kFrameCount; ++f) {
        for (UINT o = 0; o < kMaxObjects; ++o) {
            D3D12_HEAP_PROPERTIES heapProps = {};
            heapProps.Type = D3D12_HEAP_TYPE_UPLOAD;

            D3D12_RESOURCE_DESC bufferDesc = {};
            bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bufferDesc.Width = sizeof(SceneConstantBuffer);
            bufferDesc.Height = 1;
            bufferDesc.DepthOrArraySize = 1;
            bufferDesc.MipLevels = 1;
            bufferDesc.Format = DXGI_FORMAT_UNKNOWN;
            bufferDesc.SampleDesc.Count = 1;
            bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

            ThrowIfFailed(m_device->CreateCommittedResource(
                &heapProps, D3D12_HEAP_FLAG_NONE, &bufferDesc,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                IID_PPV_ARGS(&m_constantBuffer[f][o])), "Create CB");

            D3D12_RANGE rr = { 0, 0 };
            ThrowIfFailed(m_constantBuffer[f][o]->Map(0, &rr, &m_cbvDataBegin[f][o]),
                "Map CB");
        }
    }
}

bool D3D12App::Initialize(HWND hwnd) {
    m_hwnd = hwnd;
    try {
        EnableDebugLayer();
        CreateDevice();
        CreateCommandObjects();
        CreateSwapChain(hwnd);
        CreateDescriptorHeaps();
        CreateDepthStencil();

        CreateGeometryPassRootSignature();
        CreateGeometryPassPipelineState();

        m_renderingSystem = std::make_unique<RenderingSystem>();
        m_renderingSystem->Initialize(m_device.Get(), kWidth, kHeight);

        CreateSRVHeap();

        ThrowIfFailed(m_commandAllocators[0]->Reset());
        ThrowIfFailed(m_commandList->Reset(m_commandAllocators[0].Get(), nullptr));
        {
            Texture whiteTex = TextureLoader::CreateSolidTexture(
                m_device.Get(), m_commandList.Get(), 255, 255, 255, 255);
            m_defaultWhiteTexIndex = (int)m_textures.size();
            m_textures.push_back(std::move(whiteTex));
            int whiteResIdx = m_defaultWhiteTexIndex;

            Texture blackTex = TextureLoader::CreateSolidTexture(
                m_device.Get(), m_commandList.Get(), 0, 0, 0, 255);
            m_defaultBlackTexIndex = (int)m_textures.size();
            m_textures.push_back(std::move(blackTex));
            int blackResIdx = m_defaultBlackTexIndex;

            D3D12_CPU_DESCRIPTOR_HANDLE heapStart =
                m_srvHeap->GetCPUDescriptorHandleForHeapStart();

            const int resIndices[5] = {
                whiteResIdx, whiteResIdx, blackResIdx, whiteResIdx, whiteResIdx
            };

            for (int i = 0; i < 5; ++i) {
                D3D12_CPU_DESCRIPTOR_HANDLE h = heapStart;
                h.ptr += (UINT64)(m_srvHeapUsed + i) * m_srvDescriptorSize;

                D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
                srvDesc.Format = m_textures[resIndices[i]].format;
                srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                srvDesc.Texture2D.MipLevels = 1;

                m_device->CreateShaderResourceView(
                    m_textures[resIndices[i]].resource.Get(), &srvDesc, h);
            }

            m_defaultBlockSrv = (int)m_srvHeapUsed;  
            m_defaultWhiteSrv = m_defaultBlockSrv + 0;  
            m_defaultBlackSrv = m_defaultBlockSrv + 2; 

            m_srvHeapUsed += 5;

            char buf[128];
            sprintf_s(buf, "[SRV] Default material block: base=%d (0=W,1=W,2=B,3=W,4=W)\n",
                m_defaultBlockSrv);
            OutputDebugStringA(buf);
        }

        {
            const int tilesX = m_terrainConfig.tilesX;
            const int tilesZ = m_terrainConfig.tilesZ;
            const int tileSizePx = 512;

            Texture atlas = TextureLoader::CreateTextureAtlas(
                m_device.Get(), m_commandList.Get(),
                m_terrainConfig.albedoPattern,
                tilesX, tilesZ, tileSizePx);

            m_textures.push_back(std::move(atlas));

            m_terrainAlbedoSrv = RegisterTexture(
                m_device.Get(), m_srvHeap.Get(),
                m_srvHeapUsed, m_srvHeapCapacity,
                m_srvDescriptorSize,
                m_textures.back());

            char buf[128];
            sprintf_s(buf, "[SRV] Terrain albedo atlas srv=%d\n", m_terrainAlbedoSrv);
            OutputDebugStringA(buf);
        }

        {
            D3D12_CPU_DESCRIPTOR_HANDLE heapStart =
                m_srvHeap->GetCPUDescriptorHandleForHeapStart();

            const int resIndices[5] = {
                -1,                    
                m_defaultWhiteTexIndex,  
                m_defaultBlackTexIndex,  
                m_defaultWhiteTexIndex, 
                m_defaultWhiteTexIndex,  
            };


            const UINT blockBase = m_srvHeapUsed;

            {
                D3D12_CPU_DESCRIPTOR_HANDLE h = heapStart;
                h.ptr += (UINT64)(blockBase + 0) * m_srvDescriptorSize;

                D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
                srvDesc.Format = m_textures.back().format;  
                srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                srvDesc.Texture2D.MipLevels = 1;

                m_device->CreateShaderResourceView(
                    m_textures.back().resource.Get(), &srvDesc, h);
            }

            for (int i = 1; i < 5; ++i) {
                D3D12_CPU_DESCRIPTOR_HANDLE h = heapStart;
                h.ptr += (UINT64)(blockBase + i) * m_srvDescriptorSize;

                D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
                srvDesc.Format = m_textures[resIndices[i]].format;
                srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                srvDesc.Texture2D.MipLevels = 1;

                m_device->CreateShaderResourceView(
                    m_textures[resIndices[i]].resource.Get(), &srvDesc, h);
            }

            m_terrainBlockSrv = (int)blockBase;
            m_srvHeapUsed += 5;

            char buf[128];
            sprintf_s(buf, "[SRV] Terrain material block: base=%d (0=atlas,1=W,2=B,3=W,4=W)\n",
                m_terrainBlockSrv);
            OutputDebugStringA(buf);
        }

        if (!LoadAllHeightmaps()) {
            OutputDebugStringA("[Terrain] Failed to load heightmaps\n");
            return false;
        }

        {
            if (m_terrainConfig.tilesX != m_terrainConfig.tilesZ) {
                OutputDebugStringA("[QuadTree] Only square worlds supported for now\n");
                return false;
            }

            m_quadRoot = BuildQuadTree(
                0, 0,
                m_terrainConfig.tilesX,
                0);

            char buf[128];
            sprintf_s(buf, "[Scene] m_objects.size() = %zu, kMaxObjects = %u\n",
                m_objects.size(), kMaxObjects);
            OutputDebugStringA(buf);

            m_terrainMeshCount = (UINT)m_objects.size();

            sprintf_s(buf, "[QuadTree] terrain mesh count = %u\n", m_terrainMeshCount);
            OutputDebugStringA(buf);

            for (auto& obj : m_objects) {
                if (!obj.vertices.empty()) CreateMeshBuffers(obj);
            }
        }

       

        // A static high-resolution sphere provides a repeatable mesh shader workload.
        if (m_objects.size() < kMaxObjects) {
            SceneObject sphere = CreateUVSphere(180.0f, 256, 128);
            XMStoreFloat4x4(&sphere.world, XMMatrixTranslation(0.0f, SampleHeightWorld(0.0f, 0.0f) + 250.0f, 0.0f));
            sphere.materials[0].textureIndex = m_defaultBlockSrv;
            auto meshlets = BuildMeshlets(sphere.indices, sphere.vertices.size());
            char info[256];
            sprintf_s(info, "[Mesh] vertices=%zu triangles=%zu meshlets=%zu\n", sphere.vertices.size(), sphere.indices.size()/3, meshlets.meshlets.size());
            OutputDebugStringA(info);
            CreateMeshBuffers(sphere);
            if (m_meshPipeline.Initialize(m_device.Get())) {
                m_meshPipeline.Upload(m_device.Get(), meshlets);
                m_meshObject = (UINT)m_objects.size();
            } else OutputDebugStringA("[Mesh] Mesh shaders unavailable; using indexed rendering\n");
            m_objects.push_back(std::move(sphere));
        }
        if (m_objects.empty()) {
            OutputDebugStringA("[Scene] No models loaded\n");
            return false;
        }

        m_renderingSystem->CreateIBLResources(m_device.Get(), m_commandList.Get());

        ThrowIfFailed(m_commandList->Close());
        ID3D12CommandList* lists[] = { m_commandList.Get() };
        m_commandQueue->ExecuteCommandLists(1, lists);
        WaitForGpu();

        {

            for (size_t i = 0; i < m_objects.size(); ++i) {
                if (!m_objects[i].vertexBuffer || !m_objects[i].indexBuffer) {
                    char b[128];
                    sprintf_s(b, "[Scene] Object %zu has NULL buffers!\n", i);
                    OutputDebugStringA(b);
                }
            }

            m_rtShadows = std::make_unique<RayTracedShadows>();
            ThrowIfFailed(m_commandAllocators[0]->Reset());
            ThrowIfFailed(m_commandList->Reset(m_commandAllocators[0].Get(), nullptr));

            bool rtOK = m_rtShadows->Initialize(m_device.Get(), m_commandList.Get(), kWidth, kHeight);

            if (rtOK) {
                m_rtBlasByObject.assign(m_objects.size(), -1);
                for (size_t i = 0; i < m_objects.size(); ++i) {
                    const auto& obj = m_objects[i];
                    if (obj.indexCount == 0) continue;

                    UINT count = i < m_terrainMeshCount
                        ? UINT((m_terrainConfig.gridRes-1)*(m_terrainConfig.gridRes-1)*6)
                        : obj.indexCount;
                    if (!m_rtShadows->BuildBLAS(m_commandList.Get(), obj.vertexBuffer.Get(),
                        (UINT)obj.vertices.size(), sizeof(Vertex), obj.indexBuffer.Get(), count))
                        throw std::runtime_error("RT BLAS build failed");
                    m_rtBlasByObject[i] = m_rtShadows->GetBLASCount()-1;
                }
                UpdateRTScene();
            }
            else {
                OutputDebugStringA("[RT] Not supported or failed to init — using shadow maps\n");
                m_rtShadows.reset();
            }

            ThrowIfFailed(m_commandList->Close());
            ID3D12CommandList* lists2[] = { m_commandList.Get() };
            m_commandQueue->ExecuteCommandLists(1, lists2);
            WaitForGpu();

            if (rtOK) OutputDebugStringA("[RT] Shadows ready\n");
        }

        for (auto& obj : m_objects) {
            obj.vbUpload.Reset();
            obj.ibUpload.Reset();
        }

        CreateConstantBuffers();

        m_shadowMap = std::make_unique<ShadowMapSystem>();
        m_shadowMap->Initialize(m_device.Get());
        CreateShadowPassRootSignature();
        CreateShadowPassPipelineState();
        OutputDebugStringA("[Shadow] ShadowMapSystem initialized\n");

        m_taa = std::make_unique<TAASystem>();
        m_taa->Initialize(m_device.Get(), kWidth, kHeight);
        m_taa->SetEnabled(false); 
        OutputDebugStringA("[TAA] System ready (toggle: T)\n");

        m_sunDirection = XMFLOAT3(0.6f, -0.25f, 0.4f);

        m_viewport = { 0.0f, 0.0f, (float)kWidth, (float)kHeight, 0.0f, 1.0f };
        m_scissorRect = { 0, 0, (LONG)kWidth, (LONG)kHeight };

        m_atmosphereParams.sunDirection = m_sunDirection;
        m_atmosphereParams.skyEnabled = true;
        m_atmosphereParams.fogEnabled = true;
        ApplyAtmospherePreset(false);

        {
            XMVECTOR d = XMVector3Normalize(XMLoadFloat3(&m_sunDirection));
            float y = XMVectorGetY(d);
            m_sunPitch = asinf(-y);
            m_sunYaw = atan2f(XMVectorGetX(d), XMVectorGetZ(d));
        }

        m_camera.SaveCurrentAsPrev();
        OutputDebugStringA("\n=== Scene Init Complete ===\n");
        return true;
    }
    catch (std::exception& e) {
        char buffer[512];
        sprintf_s(buffer, "Init failed: %s\n", e.what());
        OutputDebugStringA(buffer);
        MessageBoxA(nullptr, buffer, "Error", MB_ICONERROR);
        return false;
    }
}



void D3D12App::UpdateConstantBuffer(uint32_t frameIndex) {
    m_textureAnimTime += 0.016f;
    m_camera.Update((float)kWidth / kHeight);

    XMMATRIX view = m_camera.GetViewMatrix();
    XMMATRIX proj = m_camera.GetProjectionMatrix();

    XMMATRIX prevView = m_camera.GetPrevViewMatrix();
    XMMATRIX prevProj = m_camera.GetPrevProjectionMatrix();

    for (UINT o = 0; o < (UINT)m_objects.size() && o < kMaxObjects; ++o) {
        XMMATRIX world = XMLoadFloat4x4(&m_objects[o].world);
        XMMATRIX wvp = world * view * proj;
        XMMATRIX prevWvp = world * prevView * prevProj;

        auto& obj = m_objects[o];
        SceneConstantBuffer cb = {};
        XMStoreFloat4x4(&cb.worldViewProj, XMMatrixTranspose(wvp));
        XMStoreFloat4x4(&cb.world, XMMatrixTranspose(world));
        XMStoreFloat4x4(&cb.prevWorldViewProj, XMMatrixTranspose(prevWvp));

        cb.textureScale = XMFLOAT2(1.0f, 1.0f);
        cb.textureOffset = XMFLOAT2(0.0f, 0.0f);
        cb.invResolution = XMFLOAT2(1.0f / kWidth, 1.0f / kHeight);

        const Material& mat = obj.materials.empty() ? Material{} : obj.materials[0];
        cb.materialFactor = XMFLOAT4(
            mat.roughnessFactor,
            mat.metallicFactor,
            mat.aoFactor,
            obj.hasTextures ? 1.0f : 0.0f
        );

        bool isTerrain = (o < m_terrainMeshCount);
        if (isTerrain && m_terrainAnimEnabled) {
            float heightModifier = 1.0f + 0.15f * sinf(m_totalTime * 0.5f);
            float heightOffset = 250.0f * sinf(m_totalTime * 0.3f);
            cb.terrainAnim = XMFLOAT4(heightModifier, heightOffset,
                m_totalTime, 1.0f);
        }
        else {
            cb.terrainAnim = XMFLOAT4(1.0f, 0.0f, 0.0f, 0.0f);
        }

        memcpy(m_cbvDataBegin[frameIndex][o], &cb, sizeof(SceneConstantBuffer));
    }
}

void D3D12App::CreateGeometryPassRootSignature() {
    D3D12_ROOT_PARAMETER rootParams[2];

    rootParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rootParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rootParams[0].Descriptor.ShaderRegister = 0;
    rootParams[0].Descriptor.RegisterSpace = 0;

    D3D12_DESCRIPTOR_RANGE descRange = {};
    descRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    descRange.NumDescriptors = 5;
    descRange.BaseShaderRegister = 0;
    descRange.RegisterSpace = 0;
    descRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    rootParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rootParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    rootParams[1].DescriptorTable.NumDescriptorRanges = 1;
    rootParams[1].DescriptorTable.pDescriptorRanges = &descRange;

    D3D12_STATIC_SAMPLER_DESC sampler = {};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.ShaderRegister = 0;
    sampler.RegisterSpace = 0;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rootSigDesc = {};
    rootSigDesc.NumParameters = 2;
    rootSigDesc.pParameters = rootParams;
    rootSigDesc.NumStaticSamplers = 1;
    rootSigDesc.pStaticSamplers = &sampler;
    rootSigDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ComPtr<ID3DBlob> signature;
    ComPtr<ID3DBlob> error;
    HRESULT hr = D3D12SerializeRootSignature(&rootSigDesc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error);

    if (FAILED(hr)) {
        if (error) OutputDebugStringA((char*)error->GetBufferPointer());
        ThrowIfFailed(hr, "Serialize geometry root signature");
    }

    hr = m_device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(),
        IID_PPV_ARGS(&m_geometryRootSignature));
    ThrowIfFailed(hr, "Create geometry root signature");
}

void D3D12App::CreateGeometryPassPipelineState() {
    ComPtr<ID3DBlob> vs, ps, error;

    UINT compileFlags = 0;
#ifdef _DEBUG
    compileFlags = D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#endif

    HRESULT hr = D3DCompile(Shaders::GeometryVS, strlen(Shaders::GeometryVS),
        "VS", nullptr, nullptr, "main", "vs_5_0", compileFlags, 0, &vs, &error);

    if (FAILED(hr)) {
        if (error) OutputDebugStringA((char*)error->GetBufferPointer());
        ThrowIfFailed(hr, "Compile geometry VS");
    }

    hr = D3DCompile(Shaders::GeometryPS, strlen(Shaders::GeometryPS),
        "PS", nullptr, nullptr, "main", "ps_5_0", compileFlags, 0, &ps, &error);
    if (FAILED(hr)) {
        if (error) OutputDebugStringA((char*)error->GetBufferPointer());
        ThrowIfFailed(hr, "Compile geometry PS");
    }

    D3D12_INPUT_ELEMENT_DESC inputDesc[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 }
    };

    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.InputLayout = { inputDesc, _countof(inputDesc) };
    psoDesc.pRootSignature = m_geometryRootSignature.Get();
    psoDesc.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
    psoDesc.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };

    psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    psoDesc.RasterizerState.FrontCounterClockwise = FALSE;
    psoDesc.RasterizerState.DepthClipEnable = TRUE;

    psoDesc.DepthStencilState.DepthEnable = TRUE;
    psoDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    psoDesc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;

    psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    psoDesc.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    psoDesc.BlendState.RenderTarget[2].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    psoDesc.BlendState.RenderTarget[3].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    psoDesc.BlendState.RenderTarget[4].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

    psoDesc.SampleMask = UINT_MAX;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.NumRenderTargets = 5;

    psoDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    psoDesc.RTVFormats[1] = DXGI_FORMAT_R32G32B32A32_FLOAT;
    psoDesc.RTVFormats[2] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    psoDesc.RTVFormats[3] = DXGI_FORMAT_R8G8B8A8_UNORM;
    psoDesc.RTVFormats[4] = DXGI_FORMAT_R16G16_FLOAT;

    psoDesc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    psoDesc.SampleDesc.Count = 1;

    hr = m_device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&m_geometryPSO));
    ThrowIfFailed(hr, "Create geometry PSO");
}

void D3D12App::RenderFrame() {
    try {
        m_frameIndex = m_swapChain->GetCurrentBackBufferIndex();
        XMFLOAT3 cameraPos = m_camera.GetPosition();

        if (m_keyN && !m_prevKeyN) {
            m_atmosphereParams.skyEnabled = !m_atmosphereParams.skyEnabled;
            OutputDebugStringA(m_atmosphereParams.skyEnabled
                ? "[Atmosphere] sky ON\n" : "[Atmosphere] sky OFF\n");
        }
        if (m_keyM && !m_prevKeyM) {
            m_atmosphereParams.fogEnabled = !m_atmosphereParams.fogEnabled;
            OutputDebugStringA(m_atmosphereParams.fogEnabled
                ? "[Atmosphere] fog ON\n" : "[Atmosphere] fog OFF\n");
        }
        if (m_keyB && !m_prevKeyB) {
            static bool s_dirty = false;
            s_dirty = !s_dirty;
            ApplyAtmospherePreset(s_dirty);
        }
        m_prevKeyN = m_keyN;
        m_prevKeyM = m_keyM;
        m_prevKeyB = m_keyB;
        {
            float dt = 0.016f;
            if (m_keyZ) m_sunYaw += 0.8f * dt;
            if (m_keyX) m_sunYaw -= 0.8f * dt;
            if (m_keyC) m_sunPitch += 0.8f * dt;
            if (m_keyV) m_sunPitch -= 0.8f * dt;
            m_sunPitch = std::max(-1.4f, std::min(1.4f, m_sunPitch));
            UpdateSunFromYawPitch();
        }

        WaitForPreviousFrame();

        static LARGE_INTEGER freq = {};
        static LARGE_INTEGER last = {};
        if (freq.QuadPart == 0) {
            QueryPerformanceFrequency(&freq);
            QueryPerformanceCounter(&last);
        }
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        float deltaTime = float(now.QuadPart - last.QuadPart) / float(freq.QuadPart);
        last = now;

        if (deltaTime > 0.1f) deltaTime = 0.1f;
        m_totalTime += deltaTime;

        {
            if (m_keyR && !m_prevKeyR) {
                ResetCamera();
            }
            m_prevKeyR = m_keyR;

            float moveSpeed = 500.0f;

            if (GetAsyncKeyState(VK_SHIFT) & 0x8000) {
                moveSpeed *= 3.0f;
            }

            float forward = 0.0f;
            float right = 0.0f;
            float up = 0.0f;

            if (m_keyW) forward += 1.0f;
            if (m_keyS) forward -= 1.0f;
            if (m_keyD) right -= 1.0f;
            if (m_keyA) right += 1.0f;
            if (m_keyE) up += 1.0f;
            if (m_keyQ) up -= 1.0f;

            if (forward != 0.0f || right != 0.0f || up != 0.0f) {
                float len = sqrtf(forward * forward + right * right + up * up);
                if (len > 1e-6f) {
                    forward /= len;
                    right /= len;
                    up /= len;
                }
                float dist = moveSpeed * deltaTime;
                m_camera.Move(forward * dist, right * dist, up * dist);
            }
        }

        cameraPos = m_camera.GetPosition();
        if (m_taa && (m_terrainAnimEnabled || m_keyZ || m_keyX || m_keyC || m_keyV))
            m_taa->InvalidateHistory();

        ThrowIfFailed(m_commandAllocators[m_frameIndex]->Reset());
        ThrowIfFailed(m_commandList->Reset(m_commandAllocators[m_frameIndex].Get(), nullptr));

        if (m_taa) {
            XMFLOAT2 jitter = m_taa->GetJitterOffset(m_frameIndex);
            m_camera.SetJitter(jitter.x, jitter.y);
        }

        {
            XMFLOAT3 camFwd = m_camera.GetForward();
            float fovY = XM_PIDIV4;
            float aspect = (float)kWidth / (float)kHeight;
            float nearZ = 0.1f;
            float farZ = 10000.0f;

            m_shadowMap->UpdateCascades(
                m_sunDirection, cameraPos, camFwd,
                fovY, aspect, nearZ, farZ);
        }

        m_viewport = { 0.0f, 0.0f, (float)kWidth, (float)kHeight, 0.0f, 1.0f };
        m_scissorRect = { 0, 0, (LONG)kWidth, (LONG)kHeight };

        m_commandList->RSSetViewports(1, &m_viewport);
        m_commandList->RSSetScissorRects(1, &m_scissorRect);

        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        barrier.Transition.pResource = m_renderTargets[m_frameIndex].Get();
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        m_commandList->ResourceBarrier(1, &barrier);

        D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtvHandle.ptr += m_frameIndex * m_rtvDescriptorSize;
        D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle = m_dsvHeap->GetCPUDescriptorHandleForHeapStart();

        ID3D12DescriptorHeap* ppHeaps[] = { m_srvHeap.Get() };
        m_commandList->SetDescriptorHeaps(_countof(ppHeaps), ppHeaps);

        XMMATRIX view = m_camera.GetViewMatrix();
        XMMATRIX proj = m_camera.GetProjectionMatrix();
        XMMATRIX viewProj = view * proj;
        XMFLOAT4X4 viewProjF;
        XMStoreFloat4x4(&viewProjF, viewProj);

        m_frustum.ExtractFromViewProj(viewProjF);

        std::vector<RenderingSystem::RenderData> renderData;
        renderData.reserve(m_objects.size());

        UINT culledCount = 0;
        UINT terrainVisible = 0;

        auto EmitObject = [&](UINT o) {
            auto& obj = m_objects[o];
            RenderingSystem::RenderData rd = {};
            rd.meshPipeline = (o == m_meshObject) ? &m_meshPipeline : nullptr;
            rd.meshletColors = m_meshletColors;
            rd.vertexBuffer = obj.vertexBuffer.Get();
            rd.indexBuffer = obj.indexBuffer.Get();
            rd.indexCount = obj.indexCount;
            rd.cbvAddress = m_constantBuffer[m_frameIndex][o]->GetGPUVirtualAddress();
            rd.modelSrvHeap = m_srvHeap.Get();
            rd.srvDescriptorSize = m_srvDescriptorSize;
            rd.materialStartIndex = obj.materialStartIndex.data();
            rd.materialIndexCount = obj.materialIndexCount.data();
            rd.numMaterials = (UINT)obj.materials.size();
            rd.materials = obj.materials.data();
            rd.viewProj = viewProjF;
            rd.cameraPos = cameraPos;

            rd.shadowMapResource = m_shadowMap->GetDepthResource();
            const ShadowMapCB& smcb = m_shadowMap->GetConstantBufferData();
            for (int i = 0; i < 4; ++i)
                rd.lightViewProj[i] = smcb.lightViewProj[i];
            rd.cascadeSplits = smcb.cascadeSplits;
            rd.lightDirection = smcb.lightDirection;

            renderData.push_back(rd);
            };

        {
            std::vector<int> visibleNodes;
            visibleNodes.reserve(32);

            UINT terrainCulled = 0;
            TraverseQuadTree(m_quadRoot, m_frustum, cameraPos,
                visibleNodes, terrainCulled, terrainVisible);

            static UINT s_lastVisible = UINT_MAX;
            if (terrainVisible != s_lastVisible) {
                s_lastVisible = terrainVisible;
                char buf[128];
                sprintf_s(buf, "[LOD] terrain nodes visible: %u, culled: %u\n",
                    terrainVisible, terrainCulled);
                OutputDebugStringA(buf);
            }

            for (int idx : visibleNodes) {
                EmitObject((UINT)idx);
            }

            culledCount += terrainCulled;
        }

        for (UINT o = m_terrainMeshCount; o < (UINT)m_objects.size() && o < kMaxObjects; ++o) {
            auto& obj = m_objects[o];

            XMMATRIX world = XMLoadFloat4x4(&obj.world);

            XMFLOAT3 lmin = obj.bounds.min;
            XMFLOAT3 lmax = obj.bounds.max;

            XMFLOAT3 corners[8] = {
                { lmin.x, lmin.y, lmin.z }, { lmax.x, lmin.y, lmin.z },
                { lmin.x, lmax.y, lmin.z }, { lmax.x, lmax.y, lmin.z },
                { lmin.x, lmin.y, lmax.z }, { lmax.x, lmin.y, lmax.z },
                { lmin.x, lmax.y, lmax.z }, { lmax.x, lmax.y, lmax.z }
            };

            AABB worldBounds;
            for (auto& c : corners) {
                XMVECTOR p = XMVector3TransformCoord(XMLoadFloat3(&c), world);
                XMFLOAT3 wp;
                XMStoreFloat3(&wp, p);
                worldBounds.Expand(wp);
            }

            if (!m_frustum.Intersects(worldBounds)) {
                culledCount++;
                continue;
            }

            EmitObject(o);
        }




        UpdateConstantBuffer(m_frameIndex);

        m_shootCooldown = std::max(0.0f, m_shootCooldown - deltaTime);

        m_renderingSystem->Update(deltaTime);
        m_renderingSystem->SetGlobalIntensity(m_lightIntensity);

        bool rtActive = m_rtShadows &&
            (m_rtMode == RTShadowMode::Hard || m_rtMode == RTShadowMode::Soft);
        if (rtActive) {
            XMMATRIX viewNJ = m_camera.GetViewMatrix();
            XMMATRIX projNJ = m_camera.GetProjectionMatrixNoJitter();
            XMMATRIX invVP = XMMatrixInverse(nullptr, viewNJ * projNJ);

            UpdateRTScene();
            m_rtShadows->SetMode(m_rtMode);
            m_rtShadows->UpdateParams(
                m_sunDirection, cameraPos, invVP,
                m_atmosphereParams.sunIntensity,
                m_sunAngularRadiusDeg,
                m_rtMode,
                IsTAAEnabled() ? m_rtSampleIndex++ : 0);

            m_rtShadows->SetGBufferHeap(m_renderingSystem->GetGbufferSrvHeap());
            m_rtShadows->SetOutputUavSlot(m_renderingSystem->GetRtShadowUavSlot());

            m_renderingSystem->EnsureRtShadowUav(
                m_device.Get(),
                m_rtShadows->GetOutputTexture());


            m_renderingSystem->EnsureRtShadowSrv(
                m_device.Get(),
                m_rtShadows->GetOutputTexture());
        }

        if (m_rtMode == RTShadowMode::ShadowMap) {
            RenderShadowPass(m_commandList.Get());
        }


        if (m_hwnd) {
            char title[512];
            static float s_smoothedDt = 0.016f;
            s_smoothedDt = s_smoothedDt * 0.95f + deltaTime * 0.05f;
            float fps = 1.0f / std::max(0.0001f, s_smoothedDt);

            const char* presetStr = (m_atmosphereParams.mieScale > 5.0f)
                ? "DIRTY" : "CLEAN";
            const char* skyStr = m_atmosphereParams.skyEnabled ? "ON" : "OFF";
            const char* fogStr = m_atmosphereParams.fogEnabled ? "ON" : "OFF";

            const char* rtStr = "OFF";
            if (m_rtShadows) {
                if (m_rtMode == RTShadowMode::Hard) rtStr = "HARD";
                else if (m_rtMode == RTShadowMode::Soft) rtStr = "SOFT";
                else if (m_rtMode == RTShadowMode::ShadowMap) rtStr = "CSM";
            }
            else rtStr = "N/A";

            sprintf_s(title, sizeof(title),
                "Terrain LOD - vis: %u cull: %u  TAA:%s Trail:%s(%d/%d) Anim:%s T:%.1f FPS:%.1f | Atmos:%s sky:%s fog:%s | RT:%s R:%.2f°",
                terrainVisible, culledCount,
                IsTAAEnabled() ? "ON" : "OFF",
                IsSuperSamplingEnabled() ? "ON" : "OFF",
                m_taa ? m_taa->GetAccumSampleCount() : 0,
                TAASystem::kMaxAccumSamples,
                IsTerrainAnimEnabled() ? "ON" : "OFF",
                m_totalTime, fps,
                presetStr, skyStr, fogStr,
                rtStr, m_sunAngularRadiusDeg);

            SetWindowTextA(m_hwnd, title);
        }

        {
            XMMATRIX viewNJ = m_camera.GetViewMatrix();
            XMMATRIX projNJ = m_camera.GetProjectionMatrixNoJitter();
            m_renderingSystem->SetAtmosphereParams(
                m_atmosphereParams,
                viewNJ * projNJ,
                cameraPos);
        }

        D3D12_GPU_DESCRIPTOR_HANDLE rtGPU = {};
        if (rtActive) {
            rtGPU = m_renderingSystem->GetRtShadowSrvGpuHandle();
        }

        m_renderingSystem->Render(
            m_commandList.Get(),
            m_depthStencil.Get(),
            dsvHandle,
            rtvHandle,
            m_geometryRootSignature.Get(),
            m_geometryPSO.Get(),
            renderData.data(),
            (UINT)renderData.size(),
            rtGPU,
            (UINT)m_rtMode,
            rtActive ? m_rtShadows.get() : nullptr
        );

        D3D12_GPU_DESCRIPTOR_HANDLE sourceSRV =
            m_renderingSystem->GetLightingColorSRVGPUHandle();

        if (m_taa && m_taa->IsEnabled()) {
            ID3D12Resource* hist[TAASystem::kHistoryCount];
            for (int i = 0; i < TAASystem::kHistoryCount; ++i)
                hist[i] = m_taa->GetHistoryResource(i);

            m_renderingSystem->EnsureHistorySRVs(
                m_device.Get(), hist, TAASystem::kHistoryCount);

            D3D12_GPU_DESCRIPTOR_HANDLE gpuStart =
                m_renderingSystem->GetGbufferSrvHeapGPUStart();

            D3D12_GPU_DESCRIPTOR_HANDLE histSlots[TAASystem::kHistoryCount];
            for (int i = 0; i < TAASystem::kHistoryCount; ++i) {
                histSlots[i] = gpuStart;
                histSlots[i].ptr += (UINT64)(10 + i) * m_srvDescriptorSize;
            }
            m_taa->SetHistorySRVSlots(histSlots, TAASystem::kHistoryCount);

            D3D12_GPU_DESCRIPTOR_HANDLE velocitySRV =
                m_renderingSystem->GetVelocitySRVGPU();

            m_taa->Resolve(m_commandList.Get(),
                m_renderingSystem->GetGbufferSrvHeap(),
                m_renderingSystem->GetLightingColorSRVGPUHandle(),
                velocitySRV);

            int justWritten = (m_taa->GetCurrentHistoryIndex()
                + TAASystem::kHistoryCount - 1) % TAASystem::kHistoryCount;
            sourceSRV = m_taa->GetHistorySRVGPU(justWritten);
        }

        {
            m_renderingSystem->BlitToBackBuffer(
                m_commandList.Get(), rtvHandle, sourceSRV);

            D3D12_RESOURCE_BARRIER b = {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = m_renderTargets[m_frameIndex].Get();
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            m_commandList->ResourceBarrier(1, &b);
        }

        ThrowIfFailed(m_commandList->Close());

        ID3D12CommandList* commandLists[] = { m_commandList.Get() };
        m_commandQueue->ExecuteCommandLists(1, commandLists);

        m_swapChain->Present(1, 0);
        SignalFrame();

        if (m_taa) {
            XMMATRIX viewNoJitter = m_camera.GetViewMatrix();
            XMMATRIX projNoJitter = m_camera.GetProjectionMatrixNoJitter();

            XMFLOAT4X4 vpNoJitter;
            XMStoreFloat4x4(&vpNoJitter, viewNoJitter * projNoJitter);

            XMFLOAT3 camPos = m_camera.GetPosition();
            m_taa->SavePrevFrame(vpNoJitter, camPos);

            m_taa->MarkHistoryValid();
        }
        m_camera.SaveCurrentAsPrev();
    }
    catch (std::exception& e) {
        OutputDebugStringA(e.what());
    }
}



void D3D12App::WaitForPreviousFrame() {
    if (m_fence->GetCompletedValue() < m_fenceValue) {
        ThrowIfFailed(m_fence->SetEventOnCompletion(m_fenceValue, m_fenceEvent), "SetEventOnCompletion");
        WaitForSingleObject(m_fenceEvent, INFINITE);
    }
}

void D3D12App::SignalFrame() {
    m_fenceValue++;
    ThrowIfFailed(m_commandQueue->Signal(m_fence.Get(), m_fenceValue), "Signal fence");
}

void D3D12App::WaitForGpu() {
    m_fenceValue++;
    ThrowIfFailed(m_commandQueue->Signal(m_fence.Get(), m_fenceValue), "Signal fence for GPU wait");
    ThrowIfFailed(m_fence->SetEventOnCompletion(m_fenceValue, m_fenceEvent), "SetEventOnCompletion for GPU wait");
    WaitForSingleObject(m_fenceEvent, INFINITE);
}


void D3D12App::OnMouseWheel(int delta) {
    float zoomAmount = (delta > 0) ? 0.5f : -0.5f;
    m_camera.Zoom(zoomAmount);
}

void D3D12App::OnMouseDown(int x, int y) {
    m_mousePressed = true;
    m_lastMousePos.x = x;
    m_lastMousePos.y = y;
    SetCapture(GetActiveWindow());
}

void D3D12App::OnMouseUp() {
    m_mousePressed = false;
    ReleaseCapture();
}

void D3D12App::OnMouseMove(int x, int y) {
    if (m_mousePressed) {
        int dx = x - m_lastMousePos.x;
        int dy = y - m_lastMousePos.y;
        m_camera.Rotate(dx, dy);
        m_lastMousePos.x = x;
        m_lastMousePos.y = y;
    }
}

void D3D12App::OnKeyDown(WPARAM wParam) {
    if (wParam == 'Y') {
        if (!m_meshColorKeyDown) {
            m_meshletColors = !m_meshletColors;
            OutputDebugStringA(m_meshletColors
                ? (m_meshPipeline.Ready() ? "[Mesh] Meshlet visualization ON\n" : "[Mesh] Meshlet visualization ON (mesh pipeline unavailable)\n")
                : "[Mesh] Meshlet visualization OFF\n");
            if (m_taa) m_taa->InvalidateHistory();
        }
        m_meshColorKeyDown = true;
        return;
    }
    bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    static bool s_warnedNoRT = false;
    if (shift && (wParam == 'C' || wParam == 'V' || wParam == 'B' ||
        wParam == 'N' || wParam == 'M' || wParam == 'S')) {
        if (wParam == 'C' || wParam == 'S') {
            m_rtMode = wParam == 'C' ? RTShadowMode::Off : RTShadowMode::ShadowMap;
            if (m_taa) m_taa->InvalidateHistory();
            return;
        }
        if (!m_rtShadows) {
            if (!s_warnedNoRT) {
                OutputDebugStringA("[RT] Not available\n");
                s_warnedNoRT = true;
            }
        }
        else {
            if (m_taa) m_taa->InvalidateHistory();
            s_warnedNoRT = false;
            switch (wParam) {
            case 'V': m_rtMode = RTShadowMode::Hard; OutputDebugStringA("[RT] HARD\n"); break;
            case 'B': m_rtMode = RTShadowMode::Soft; OutputDebugStringA("[RT] SOFT\n"); break;
            case 'N':
                m_sunAngularRadiusDeg = std::max(0.0f, m_sunAngularRadiusDeg - 0.25f);
                {
                    char b[64];
                    sprintf_s(b, "[RT] angularRadius = %.2f deg\n", m_sunAngularRadiusDeg);
                    OutputDebugStringA(b);
                }
                break;
            case 'M':
                m_sunAngularRadiusDeg = std::min(10.0f, m_sunAngularRadiusDeg + 0.25f);
                {
                    char b[64];
                    sprintf_s(b, "[RT] angularRadius = %.2f deg\n", m_sunAngularRadiusDeg);
                    OutputDebugStringA(b);
                }
                break;
            }
        }
        return;
    }

    switch (wParam) {
    case 'W': m_keyW = true; break;
    case 'S': m_keyS = true; break;
    case 'A': m_keyA = true; break;
    case 'D': m_keyD = true; break;
    case 'Q': m_keyQ = true; break;
    case 'E': m_keyE = true; break;
    case 'R': m_keyR = true; break;
    case 'Z': m_keyZ = true; break;
    case 'X': m_keyX = true; break;
    case 'C': m_keyC = true; break;
    case 'V': m_keyV = true; break;
    case 'N': m_keyN = true; break;
    case 'M': m_keyM = true; break;
    case 'B': m_keyB = true; break;

    case VK_UP:
        m_camera.Rotate(0, -10);
        break;
    case VK_DOWN:
        m_camera.Rotate(0, 10);
        break;
    case VK_LEFT:
        m_camera.Rotate(-10, 0);
        break;
    case VK_RIGHT:
        m_camera.Rotate(10, 0);
        break;

    case 'O':
        m_lightIntensity += m_lightIntensityStep;
        if (m_lightIntensity > 5.0f) m_lightIntensity = 5.0f;
        break;
    case 'P':
        m_lightIntensity -= m_lightIntensityStep;
        if (m_lightIntensity < 0.0f) m_lightIntensity = 0.0f;
        break;
    case '0':
        m_lightIntensity = 1.0f;
        break;
    case 'T':
        ToggleTAA();
        break;
    case 'G':
        ToggleTerrainAnim();
        break;
    case 'H':
        ToggleSuperSampling();
        break;
    case VK_SPACE: {
        if (m_shootCooldown > 0.0f) break;

        XMFLOAT3 camPos = m_camera.GetPosition();

        const float aimHeight = 2.0f;  
        XMFLOAT3 aimPoint = { 0.0f, aimHeight, 0.0f };

        XMFLOAT3 toAim = {
            aimPoint.x - camPos.x,
            aimPoint.y - camPos.y,
            aimPoint.z - camPos.z
        };
        XMVECTOR dirV = XMVector3Normalize(XMLoadFloat3(&toAim));
        XMFLOAT3 dir;
        XMStoreFloat3(&dir, dirV);

        const float spawnForward = 1.0f;   
        const float spawnUp = 0.3f; 

        XMFLOAT3 spawn = {
            camPos.x + dir.x * spawnForward,
            camPos.y + dir.y * spawnForward + spawnUp,
            camPos.z + dir.z * spawnForward
        };

        if (!m_renderingSystem->SpawnProjectile(
            spawn, dir,
            XMFLOAT4(1.0f, 0.6f, 0.2f, 1.0f),
            20.0f, 0.5f, 25.0f, 10.0f, 3.0f)) {
            OutputDebugStringA("[Spawn] pool full\n");
        }
        m_shootCooldown = 0.15f;
        break;
    }
    }
}

void D3D12App::OnKeyUp(WPARAM wParam) {
    if (wParam == 'Y') { m_meshColorKeyDown = false; return; }
    switch (wParam) {
    case 'W': m_keyW = false; break;
    case 'S': m_keyS = false; break;
    case 'A': m_keyA = false; break;
    case 'D': m_keyD = false; break;
    case 'Q': m_keyQ = false; break;
    case 'E': m_keyE = false; break;
    case 'R': m_keyR = false; break;
    case 'Z': m_keyZ = false; break;
    case 'X': m_keyX = false; break;
    case 'C': m_keyC = false; break;
    case 'V': m_keyV = false; break;
    case 'N': m_keyN = false; break;
    case 'M': m_keyM = false; break;
    case 'B': m_keyB = false; break;
    }
}

void D3D12App::ResetCamera() {
    m_camera.Reset();
    if (m_taa) m_taa->InvalidateHistory();
    m_hasPrevFrame = false;
    OutputDebugStringA("Camera reset\n");
}


bool D3D12App::LoadSceneObject(const std::string& objPath,
    const std::string& basePath,
    const DirectX::XMFLOAT4X4& world,
    SceneObject& outObject,
    const MaterialPaths& paths)
{
    try {
        ModelData data = ModelLoader::LoadOBJ(objPath, basePath);

        outObject.vertices = std::move(data.vertices);
        outObject.indices = std::move(data.indices);
        outObject.materials = std::move(data.materials);
        outObject.materialStartIndex = std::move(data.materialStartIndex);
        outObject.materialIndexCount = std::move(data.materialIndexCount);
        outObject.indexCount = (UINT)outObject.indices.size();
        outObject.world = world;

        auto fileExists = [](const std::string& path) -> bool {
            if (path.empty()) return false;
            DWORD attrs = GetFileAttributesA(path.c_str());
            return attrs != INVALID_FILE_ATTRIBUTES;
            };

        for (auto& mat : outObject.materials) {
            mat.albedoTexturePath = paths.albedo;
            mat.normalTexturePath = paths.normal;
            mat.roughnessTexturePath = paths.roughness;
            mat.metallicTexturePath = paths.metallic;
            mat.aoTexturePath = paths.ao;

            int a, r, m, o, n;
            LoadMaterialBlock(paths, a, r, m, o, n);

            mat.albedoSrv = a;
            mat.roughnessSrv = r;
            mat.metallicSrv = m;
            mat.aoSrv = o;
            mat.normalSrv = n;

            mat.textureIndex = a;   

            char buf[256];
            sprintf_s(buf, "[Material] '%s': base=%d (A=%d R=%d M=%d AO=%d N=%d)\n",
                mat.name.c_str(), a, a, r, m, o, n);
            OutputDebugStringA(buf);
        }

        outObject.hasTextures = !outObject.materials.empty() &&
            outObject.materials[0].albedoSrv >= 0;

        CreateMeshBuffers(outObject);

        char buf[512];
        sprintf_s(buf, "[Scene] Loaded '%s': %zu verts, %zu idx, %zu materials\n",
            objPath.c_str(), outObject.vertices.size(),
            outObject.indices.size(), outObject.materials.size());
        OutputDebugStringA(buf);
        return true;
    }
    catch (std::exception& e) {
        char buf[512];
        sprintf_s(buf, "[Scene] Failed to load '%s': %s\n", objPath.c_str(), e.what());
        OutputDebugStringA(buf);
        return false;
    }
}

void D3D12App::CreateMeshBuffers(SceneObject& obj) {
    if (obj.vertices.empty() || obj.indices.empty()) return;
    
    UpdateObjectBounds(obj);

    D3D12_HEAP_PROPERTIES uploadHeapProps = {};
    uploadHeapProps.Type = D3D12_HEAP_TYPE_UPLOAD;

    D3D12_HEAP_PROPERTIES defaultHeapProps = {};
    defaultHeapProps.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC bufferDesc = {};
    bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDesc.Height = 1;
    bufferDesc.DepthOrArraySize = 1;
    bufferDesc.MipLevels = 1;
    bufferDesc.Format = DXGI_FORMAT_UNKNOWN;
    bufferDesc.SampleDesc.Count = 1;
    bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    const UINT vbSize = (UINT)(sizeof(Vertex) * obj.vertices.size());
    bufferDesc.Width = vbSize;

    ThrowIfFailed(m_device->CreateCommittedResource(
        &uploadHeapProps, D3D12_HEAP_FLAG_NONE, &bufferDesc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
        IID_PPV_ARGS(&obj.vbUpload)), "Create VB upload");

    void* data = nullptr;
    ThrowIfFailed(obj.vbUpload->Map(0, nullptr, &data), "Map VB upload");
    memcpy(data, obj.vertices.data(), vbSize);
    obj.vbUpload->Unmap(0, nullptr);

    ThrowIfFailed(m_device->CreateCommittedResource(
        &defaultHeapProps, D3D12_HEAP_FLAG_NONE, &bufferDesc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
        IID_PPV_ARGS(&obj.vertexBuffer)), "Create VB");

    const UINT ibSize = (UINT)(sizeof(uint32_t) * obj.indices.size());
    bufferDesc.Width = ibSize;

    ThrowIfFailed(m_device->CreateCommittedResource(
        &uploadHeapProps, D3D12_HEAP_FLAG_NONE, &bufferDesc,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
        IID_PPV_ARGS(&obj.ibUpload)), "Create IB upload");

    ThrowIfFailed(obj.ibUpload->Map(0, nullptr, &data), "Map IB upload");
    memcpy(data, obj.indices.data(), ibSize);
    obj.ibUpload->Unmap(0, nullptr);

    ThrowIfFailed(m_device->CreateCommittedResource(
        &defaultHeapProps, D3D12_HEAP_FLAG_NONE, &bufferDesc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
        IID_PPV_ARGS(&obj.indexBuffer)), "Create IB");

    m_commandList->CopyResource(obj.vertexBuffer.Get(), obj.vbUpload.Get());
    m_commandList->CopyResource(obj.indexBuffer.Get(), obj.ibUpload.Get());

    D3D12_RESOURCE_BARRIER barriers[2] = {};
    barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[0].Transition.pResource = obj.vertexBuffer.Get();
    barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barriers[0].Transition.StateAfter = (D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

    barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[1].Transition.pResource = obj.indexBuffer.Get();
    barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barriers[1].Transition.StateAfter = (D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barriers[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

    m_commandList->ResourceBarrier(2, barriers);

    obj.vbv.BufferLocation = obj.vertexBuffer->GetGPUVirtualAddress();
    obj.vbv.StrideInBytes = sizeof(Vertex);
    obj.vbv.SizeInBytes = vbSize;

    obj.ibv.BufferLocation = obj.indexBuffer->GetGPUVirtualAddress();
    obj.ibv.Format = DXGI_FORMAT_R32_UINT;
    obj.ibv.SizeInBytes = ibSize;
}

SceneObject D3D12App::CreateTerrainTileFromHeightmap(
    const std::vector<float>& heightmap,
    int heightmapWidth, int heightmapHeight,
    int gridRes,
    float worldSize,
    float heightMin, float heightMax,
    float heightScale)
{
    SceneObject tile;

    const float invRange = 1.0f / std::max(1e-6f, heightMax - heightMin);

    auto sampleHeight = [&](float u, float v) -> float {
        float px = u * (heightmapWidth - 1);
        float py = v * (heightmapHeight - 1);
        int x0 = (int)px;
        int y0 = (int)py;
        int x1 = std::min(x0 + 1, heightmapWidth - 1);
        int y1 = std::min(y0 + 1, heightmapHeight - 1);
        float fx = px - x0;
        float fy = py - y0;

        auto at = [&](int x, int y) {
            return heightmap[y * heightmapWidth + x];
            };

        float h00 = at(x0, y0);
        float h10 = at(x1, y0);
        float h01 = at(x0, y1);
        float h11 = at(x1, y1);

        float h0 = h00 * (1 - fx) + h10 * fx;
        float h1 = h01 * (1 - fx) + h11 * fx;
        return h0 * (1 - fy) + h1 * fy;
        };

    const float step = worldSize / (gridRes - 1);

    for (int z = 0; z < gridRes; ++z) {
        for (int x = 0; x < gridRes; ++x) {
            float u = (float)x / (gridRes - 1);
            float v = (float)z / (gridRes - 1);

            float rawH = sampleHeight(u, v);
            float h = (rawH - heightMin) * invRange; 
            h = std::max(0.0f, std::min(1.0f, h));    

            Vertex vtx;
            vtx.position.x = u * worldSize - worldSize * 0.5f;
            vtx.position.y = h * heightScale;
            vtx.position.z = v * worldSize - worldSize * 0.5f;
            vtx.normal = XMFLOAT3(0, 1, 0);  
            vtx.texcoord = XMFLOAT2(u, v);
            tile.vertices.push_back(vtx);
        }
    }


    for (int z = 1; z < gridRes - 1; ++z) {
        for (int x = 1; x < gridRes - 1; ++x) {
            int idx = z * gridRes + x;
            int left = z * gridRes + (x - 1);
            int right = z * gridRes + (x + 1);
            int up = (z - 1) * gridRes + x;
            int down = (z + 1) * gridRes + x;

            XMVECTOR pL = XMLoadFloat3(&tile.vertices[left].position);
            XMVECTOR pR = XMLoadFloat3(&tile.vertices[right].position);
            XMVECTOR pU = XMLoadFloat3(&tile.vertices[up].position);
            XMVECTOR pD = XMLoadFloat3(&tile.vertices[down].position);

            XMVECTOR dx = pR - pL;
            XMVECTOR dz = pD - pU;
            XMVECTOR n = XMVector3Normalize(XMVector3Cross(dz, dx));

            XMStoreFloat3(&tile.vertices[idx].normal, n);
        }
    }


    for (int z = 0; z < gridRes - 1; ++z) {
        for (int x = 0; x < gridRes - 1; ++x) {
            uint32_t a = z * gridRes + x;
            uint32_t b = z * gridRes + (x + 1);
            uint32_t c = (z + 1) * gridRes + x;
            uint32_t d = (z + 1) * gridRes + (x + 1);


            tile.indices.push_back(a);
            tile.indices.push_back(c);
            tile.indices.push_back(b);

            tile.indices.push_back(b);
            tile.indices.push_back(c);
            tile.indices.push_back(d);
        }
    }

    Material mat;
    mat.name = "terrain";
    mat.roughnessFactor = 0.8f;
    mat.metallicFactor = 0.0f;
    mat.aoFactor = 1.0f;
    mat.albedoFactor = XMFLOAT3(0.5f, 0.5f, 0.5f);

    tile.materials.push_back(mat);
    tile.materialStartIndex.push_back(0);
    tile.materialIndexCount.push_back((uint32_t)tile.indices.size());
    tile.indexCount = (uint32_t)tile.indices.size();
    tile.hasTextures = false;   

    return tile;
}

float D3D12App::SampleHeightWorld(float wx, float wz) const {
    const float tileWorldSize = m_terrainConfig.worldSize;
    const int   tilesX = m_terrainConfig.tilesX;
    const int   tilesZ = m_terrainConfig.tilesZ;

    float fx = (wx + tilesX * tileWorldSize * 0.5f) / tileWorldSize;
    float fz = (wz + tilesZ * tileWorldSize * 0.5f) / tileWorldSize;

    int tileX = (int)floorf(fx);
    int tileZ = (int)floorf(fz);

    tileX = std::max(0, std::min(tilesX - 1, tileX));
    tileZ = std::max(0, std::min(tilesZ - 1, tileZ));

    const auto& tile = m_terrainHeightmaps[tileZ][tileX];
    if (tile.heights.empty()) return 0.0f;

    float u = fx - (float)tileX;
    float v = fz - (float)tileZ;

    float px = u * (tile.width - 1);
    float py = v * (tile.height - 1);

    int x0 = (int)px;
    int y0 = (int)py;
    int x1 = std::min(x0 + 1, tile.width - 1);
    int y1 = std::min(y0 + 1, tile.height - 1);
    float dx = px - x0;
    float dy = py - y0;

    auto at = [&](int x, int y) {
        return tile.heights[y * tile.width + x];
        };

    float h00 = at(x0, y0);
    float h10 = at(x1, y0);
    float h01 = at(x0, y1);
    float h11 = at(x1, y1);

    float h0 = h00 * (1 - dx) + h10 * dx;
    float h1 = h01 * (1 - dx) + h11 * dx;
    float rawH = h0 * (1 - dy) + h1 * dy;

    const float invRange = 1.0f / std::max(1e-6f, m_terrainHeightMax - m_terrainHeightMin);
    float h = (rawH - m_terrainHeightMin) * invRange;
    h = std::max(0.0f, std::min(1.0f, h));

    return h * m_terrainConfig.heightScale;
}

SceneObject D3D12App::CreateTerrainMesh(
    int tilesStartX, int tilesStartY,
    int tilesPerSide,
    int gridRes,
    float nodeWorldSize,
    float worldOriginX, float worldOriginZ)
{
    SceneObject node;

    const float half = nodeWorldSize * 0.5f;
    const float step = nodeWorldSize / (gridRes - 1);
    const float centerWorldX = worldOriginX + half;
    const float centerWorldZ = worldOriginZ + half;

    const float tilesXf = (float)m_terrainConfig.tilesX;
    const float tilesZf = (float)m_terrainConfig.tilesZ;


    auto makeUV = [&](int x, int z) -> XMFLOAT2 {
        float localU = (float)x / (gridRes - 1);
        float localV = (float)z / (gridRes - 1);
        float uvU = ((float)tilesStartX + localU * tilesPerSide) / tilesXf;
        float uvV = ((float)tilesStartY + localV * tilesPerSide) / tilesZf;
        return XMFLOAT2(uvU, uvV);
        };

    for (int z = 0; z < gridRes; ++z) {
        for (int x = 0; x < gridRes; ++x) {
            float localX = -half + x * step;
            float localZ = -half + z * step;

            float wx = centerWorldX + localX;
            float wz = centerWorldZ + localZ;
            float wy = SampleHeightWorld(wx, wz);

            Vertex vtx;
            vtx.position = XMFLOAT3(localX, wy, localZ);
            vtx.normal = XMFLOAT3(0, 1, 0);
            vtx.texcoord = makeUV(x, z);
            node.vertices.push_back(vtx);
        }
    }

    for (int z = 1; z < gridRes - 1; ++z) {
        for (int x = 1; x < gridRes - 1; ++x) {
            int idx = z * gridRes + x;
            int left = z * gridRes + (x - 1);
            int right = z * gridRes + (x + 1);
            int up = (z - 1) * gridRes + x;
            int down = (z + 1) * gridRes + x;

            XMVECTOR pL = XMLoadFloat3(&node.vertices[left].position);
            XMVECTOR pR = XMLoadFloat3(&node.vertices[right].position);
            XMVECTOR pU = XMLoadFloat3(&node.vertices[up].position);
            XMVECTOR pD = XMLoadFloat3(&node.vertices[down].position);

            XMVECTOR dx = pR - pL;
            XMVECTOR dz = pD - pU;
            XMVECTOR n = XMVector3Normalize(XMVector3Cross(dz, dx));

            XMStoreFloat3(&node.vertices[idx].normal, n);
        }
    }

    for (int z = 0; z < gridRes - 1; ++z) {
        for (int x = 0; x < gridRes - 1; ++x) {
            uint32_t a = z * gridRes + x;
            uint32_t b = z * gridRes + (x + 1);
            uint32_t c = (z + 1) * gridRes + x;
            uint32_t d = (z + 1) * gridRes + (x + 1);

            node.indices.push_back(a);
            node.indices.push_back(c);
            node.indices.push_back(b);

            node.indices.push_back(b);
            node.indices.push_back(c);
            node.indices.push_back(d);
        }
    }

    const float skirtDepth = m_terrainConfig.skirtDepth;


    auto addSkirtPair = [&](int borderIdx) -> uint32_t {
        const Vertex& top = node.vertices[borderIdx];

        Vertex bot;
        bot.position = XMFLOAT3(top.position.x,
            top.position.y - skirtDepth,
            top.position.z);
        bot.normal = top.normal;      
        bot.texcoord = top.texcoord;     
        node.vertices.push_back(bot);
        return (uint32_t)(node.vertices.size() - 1);
        };

    auto stitchSkirt = [&](const std::vector<std::pair<int, uint32_t>>& pairs,
        bool flipWinding)
        {
            for (size_t i = 0; i + 1 < pairs.size(); ++i) {
                uint32_t t0 = (uint32_t)pairs[i].first;
                uint32_t b0 = pairs[i].second;
                uint32_t t1 = (uint32_t)pairs[i + 1].first;
                uint32_t b1 = pairs[i + 1].second;

                if (!flipWinding) {
                    node.indices.push_back(t0);
                    node.indices.push_back(b0);
                    node.indices.push_back(t1);

                    node.indices.push_back(t1);
                    node.indices.push_back(b0);
                    node.indices.push_back(b1);
                }
                else {
                    node.indices.push_back(t0);
                    node.indices.push_back(t1);
                    node.indices.push_back(b0);

                    node.indices.push_back(t1);
                    node.indices.push_back(b1);
                    node.indices.push_back(b0);
                }
            }
        };


    {
        std::vector<std::pair<int, uint32_t>> pairs;
        pairs.reserve(gridRes);
        for (int x = 0; x < gridRes; ++x) {
            int borderIdx = 0 * gridRes + x; 
            pairs.push_back({ borderIdx, addSkirtPair(borderIdx) });
        }
        stitchSkirt(pairs, false);
    }

    {
        std::vector<std::pair<int, uint32_t>> pairs;
        pairs.reserve(gridRes);
        for (int x = 0; x < gridRes; ++x) {
            int borderIdx = (gridRes - 1) * gridRes + x;
            pairs.push_back({ borderIdx, addSkirtPair(borderIdx) });
        }
        stitchSkirt(pairs, true);
    }

    {
        std::vector<std::pair<int, uint32_t>> pairs;
        pairs.reserve(gridRes);
        for (int z = 0; z < gridRes; ++z) {
            int borderIdx = z * gridRes + 0;
            pairs.push_back({ borderIdx, addSkirtPair(borderIdx) });
        }
        stitchSkirt(pairs, true);
    }

    {
        std::vector<std::pair<int, uint32_t>> pairs;
        pairs.reserve(gridRes);
        for (int z = 0; z < gridRes; ++z) {
            int borderIdx = z * gridRes + (gridRes - 1);
            pairs.push_back({ borderIdx, addSkirtPair(borderIdx) });
        }
        stitchSkirt(pairs, false);
    }

    Material mat;
    mat.name = "terrain";
    mat.roughnessFactor = 0.8f;
    mat.metallicFactor = 0.0f;
    mat.aoFactor = 1.0f;
    mat.albedoFactor = XMFLOAT3(0.5f, 0.5f, 0.5f);

    node.materials.push_back(mat);
    node.materialStartIndex.push_back(0);
    node.materialIndexCount.push_back((uint32_t)node.indices.size());
    node.indexCount = (uint32_t)node.indices.size();
    node.hasTextures = false;

    XMStoreFloat4x4(&node.world, XMMatrixIdentity());

    return node;
}

int D3D12App::LoadMaterialBlock(const MaterialPaths& paths,
    int& outAlbedo, int& outRoughness,
    int& outMetallic, int& outAO, int& outNormal)
{
    if (m_srvHeapUsed + 5 > m_srvHeapCapacity) return -1;

    int base = (int)m_srvHeapUsed;

    auto fileExists = [](const std::string& path) -> bool {
        if (path.empty()) return false;
        DWORD attrs = GetFileAttributesA(path.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES;
        };

    int resIdx[5] = { -1, -1, -1, -1, -1 };
    const std::string* paths5[5] = {
        &paths.albedo, &paths.roughness, &paths.metallic, &paths.ao, &paths.normal
    };

    for (int i = 0; i < 5; ++i) {
        if (fileExists(*paths5[i])) {
            Texture t = TextureLoader::LoadTexture(
                m_device.Get(), m_commandList.Get(), *paths5[i]);
            resIdx[i] = (int)m_textures.size();
            m_textures.push_back(std::move(t));
        }
    }

    if (resIdx[0] < 0) {
        OutputDebugStringA("[Mat] albedo missing\n");
        return -1;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE heapStart =
        m_srvHeap->GetCPUDescriptorHandleForHeapStart();

    for (int i = 0; i < 5; ++i) {
        int texIdx;
        switch (i) {
        case 0: texIdx = resIdx[0]; break;
        case 1: texIdx = (resIdx[1] >= 0) ? resIdx[1] : m_defaultWhiteTexIndex; break;
        case 2: texIdx = (resIdx[2] >= 0) ? resIdx[2] : m_defaultBlackTexIndex; break;
        case 3: texIdx = (resIdx[3] >= 0) ? resIdx[3] : m_defaultWhiteTexIndex; break;
        case 4: texIdx = (resIdx[4] >= 0) ? resIdx[4] : m_defaultWhiteTexIndex; break;
        }

        D3D12_CPU_DESCRIPTOR_HANDLE h = heapStart;
        h.ptr += (UINT64)(m_srvHeapUsed + i) * m_srvDescriptorSize;

        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
        srvDesc.Format = m_textures[texIdx].format;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.Texture2D.MipLevels = 1;

        m_device->CreateShaderResourceView(m_textures[texIdx].resource.Get(), &srvDesc, h);
    }

    outAlbedo = base + 0;
    outRoughness = base + 1;
    outMetallic = base + 2;
    outAO = base + 3;
    outNormal = base + 4;

    m_srvHeapUsed += 5;
    return base;
}

void D3D12App::UpdateObjectBounds(SceneObject& obj) {
    obj.bounds = AABB{};
    for (const auto& v : obj.vertices) {
        obj.bounds.Expand(v.position);
    }
}

bool D3D12App::LoadAllHeightmaps() {
    const int tilesX = m_terrainConfig.tilesX;
    const int tilesZ = m_terrainConfig.tilesZ;

    m_terrainHeightmaps.clear();
    m_terrainHeightmaps.resize(tilesZ);

    float globalMin = 1e9f;
    float globalMax = -1e9f;

    int loadedCount = 0;

    for (int y = 0; y < tilesZ; ++y) {
        m_terrainHeightmaps[y].resize(tilesX);

        for (int x = 0; x < tilesX; ++x) {
            char path[256];
            m_terrainConfig.MakeHeightmapPath(y, x, path, sizeof(path));

            int w = 0, h = 0;
            auto height = TerrainLoader::LoadHeightmap(path, w, h);

            if (height.empty()) {
                char buf[256];
                sprintf_s(buf, "[Terrain] Skipping heightmap y%d x%d (empty)\n", y, x);
                OutputDebugStringA(buf);
                continue;
            }

            for (float v : height) {
                if (v < globalMin) globalMin = v;
                if (v > globalMax) globalMax = v;
            }

            auto& tile = m_terrainHeightmaps[y][x];
            tile.heights = std::move(height);
            tile.width = w;
            tile.height = h;
            loadedCount++;
        }
    }

    if (loadedCount == 0) {
        OutputDebugStringA("[Terrain] No heightmaps loaded\n");
        return false;
    }

    m_terrainHeightMin = globalMin;
    m_terrainHeightMax = globalMax;

    char buf[256];
    sprintf_s(buf, "[Terrain] Loaded %d heightmaps. GLOBAL: min=%.4f max=%.4f\n",
        loadedCount, globalMin, globalMax);
    OutputDebugStringA(buf);

    return true;
}

QuadNode* D3D12App::BuildQuadTree(
    int tilesStartX, int tilesStartY, int tilesPerSide, int level)
{
    QuadNode* node = new QuadNode();
    node->level = level;
    node->tilesStartX = tilesStartX;
    node->tilesStartY = tilesStartY;
    node->tilesPerSide = tilesPerSide;

    const float tileWorldSize = m_terrainConfig.worldSize;
    const float worldTotalX = m_terrainConfig.tilesX * tileWorldSize;
    const float worldTotalZ = m_terrainConfig.tilesZ * tileWorldSize;

    const float minX = -worldTotalX * 0.5f + tilesStartX * tileWorldSize;
    const float minZ = -worldTotalZ * 0.5f + tilesStartY * tileWorldSize;
    const float nodeWorldSize = tilesPerSide * tileWorldSize;
    const float centerWorldX = minX + nodeWorldSize * 0.5f;
    const float centerWorldZ = minZ + nodeWorldSize * 0.5f;

    SceneObject mesh = CreateTerrainMesh(
        tilesStartX, tilesStartY,
        tilesPerSide,
        m_terrainConfig.gridRes,
        nodeWorldSize,
        minX, minZ);

    auto& mat = mesh.materials[0];
    mat.albedoSrv = m_terrainBlockSrv + 0;
    mat.roughnessSrv = m_terrainBlockSrv + 1;
    mat.metallicSrv = m_terrainBlockSrv + 2;
    mat.aoSrv = m_terrainBlockSrv + 3;
    mat.normalSrv = m_terrainBlockSrv + 4;
    mat.textureIndex = m_terrainBlockSrv;
    mesh.hasTextures = true;

    XMStoreFloat4x4(&mesh.world,
        XMMatrixTranslation(centerWorldX, 0.0f, centerWorldZ));


    {
        const float maxModifier = 1.15f;
        const float maxOffset = 250.0f;

        AABB worldBounds;
        for (const auto& v : mesh.vertices) {
            XMFLOAT3 wp;
            wp.x = v.position.x + centerWorldX;
            wp.y = v.position.y * maxModifier + maxOffset;
            wp.z = v.position.z + centerWorldZ;
            worldBounds.Expand(wp);
        }

        for (const auto& v : mesh.vertices) {
            XMFLOAT3 wp;
            wp.x = v.position.x + centerWorldX;
            wp.y = v.position.y * 0.85f - maxOffset;
            wp.z = v.position.z + centerWorldZ;
            worldBounds.Expand(wp);
        }
        node->bounds = worldBounds;
    }

    node->meshIndex = (int)m_objects.size();
    m_objects.push_back(std::move(mesh));

    node->center = XMFLOAT3(centerWorldX, 0.0f, centerWorldZ);

    const float halfXZ = nodeWorldSize * 0.5f;
    const float halfY = m_terrainConfig.heightScale * 0.5f;
    node->radius = sqrtf(halfXZ * halfXZ + halfXZ * halfXZ + halfY * halfY);
    node->center.y = halfY; 

    if (tilesPerSide <= 1 || level >= m_terrainConfig.maxLevel) {
        return node;
    }

    int half = tilesPerSide / 2;
    if (half < 1) return node;

    node->children[0] = BuildQuadTree(tilesStartX, tilesStartY, half, level + 1);
    node->children[1] = BuildQuadTree(tilesStartX + half, tilesStartY, half, level + 1);
    node->children[2] = BuildQuadTree(tilesStartX, tilesStartY + half, half, level + 1);
    node->children[3] = BuildQuadTree(tilesStartX + half, tilesStartY + half, half, level + 1);

    return node;
}

void D3D12App::DestroyQuadTree(QuadNode* node) {
    if (!node) return;
    for (auto* c : node->children) DestroyQuadTree(c);
    delete node;
}

void D3D12App::CollectVisibleNodes(QuadNode* node, std::vector<int>& outMeshIndices) {
    if (!node) return;

    if (node->IsLeaf()) {
        if (node->meshIndex >= 0) outMeshIndices.push_back(node->meshIndex);
        return;
    }

    for (auto* c : node->children) CollectVisibleNodes(c, outMeshIndices);
}

void D3D12App::TraverseQuadTree(
    QuadNode* node,
    const Frustum& frustum,
    const XMFLOAT3& cameraPos,
    std::vector<int>& outMeshIndices,
    UINT& outCulledCount,
    UINT& outVisibleCount)
{
    if (!node) return;


    if (!frustum.Intersects(node->bounds)) {
        outCulledCount++;
        return;
    }

    if (node->IsLeaf()) {
        if (node->meshIndex >= 0) {
            outMeshIndices.push_back(node->meshIndex);
            outVisibleCount++;
        }
        return;
    }

    const float dx = cameraPos.x - node->center.x;
    const float dy = cameraPos.y - node->center.y;
    const float dz = cameraPos.z - node->center.z;
    const float dist = sqrtf(dx * dx + dy * dy + dz * dz);

    const float splitDist = node->radius * m_terrainConfig.splitFactor;
    const float mergeDist = node->radius * m_terrainConfig.mergeFactor;

    bool shouldSplit;
    if (node->currentlySplit) {
        shouldSplit = (dist < mergeDist);
    }
    else {
        shouldSplit = (dist < splitDist);
    }

    if (shouldSplit) {
        node->currentlySplit = true;
        for (auto* c : node->children) {
            TraverseQuadTree(c, frustum, cameraPos,
                outMeshIndices, outCulledCount, outVisibleCount);
        }
    }
    else {
        node->currentlySplit = false;
        if (node->meshIndex >= 0) {
            outMeshIndices.push_back(node->meshIndex);
            outVisibleCount++;
        }
    }
}


void D3D12App::CreateShadowPassRootSignature() {
    D3D12_ROOT_PARAMETER params[2];

    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    params[0].Descriptor.ShaderRegister = 0;
    params[0].Descriptor.RegisterSpace = 0;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    params[1].Descriptor.ShaderRegister = 1;
    params[1].Descriptor.RegisterSpace = 0;

    D3D12_ROOT_SIGNATURE_DESC rsDesc = {};
    rsDesc.NumParameters = 2;
    rsDesc.pParameters = params;
    rsDesc.NumStaticSamplers = 0;
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
        | D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS;

    ComPtr<ID3DBlob> sig, err;
    HRESULT hr = D3D12SerializeRootSignature(&rsDesc,
        D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (FAILED(hr)) {
        if (err) OutputDebugStringA((char*)err->GetBufferPointer());
        ThrowIfFailed(hr, "Serialize shadow RS");
    }
    ThrowIfFailed(m_device->CreateRootSignature(0,
        sig->GetBufferPointer(), sig->GetBufferSize(),
        IID_PPV_ARGS(&m_shadowRootSignature)), "Create shadow RS");
}

void D3D12App::CreateShadowPassPipelineState() {
    ComPtr<ID3DBlob> vs, ps, err;
    UINT flags = 0;
#ifdef _DEBUG
    flags = D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#endif

    HRESULT hr = D3DCompile(ShadowShaders::VS, strlen(ShadowShaders::VS),
        "ShadowVS", nullptr, nullptr, "main", "vs_5_0", flags, 0, &vs, &err);
    if (FAILED(hr)) {
        if (err) OutputDebugStringA((char*)err->GetBufferPointer());
        ThrowIfFailed(hr, "Compile shadow VS");
    }

    hr = D3DCompile(ShadowShaders::PS, strlen(ShadowShaders::PS),
        "ShadowPS", nullptr, nullptr, "main", "ps_5_0", flags, 0, &ps, &err);
    if (FAILED(hr)) {
        if (err) OutputDebugStringA((char*)err->GetBufferPointer());
        ThrowIfFailed(hr, "Compile shadow PS");
    }

    D3D12_INPUT_ELEMENT_DESC inputDesc[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,
          D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12,
          D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 24,
          D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 }
    };

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso = {};
    pso.InputLayout = { inputDesc, _countof(inputDesc) };
    pso.pRootSignature = m_shadowRootSignature.Get();
    pso.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
    pso.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };

    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.FrontCounterClockwise = FALSE;
    pso.RasterizerState.DepthClipEnable = TRUE;

    pso.RasterizerState.DepthBias = 1000;            
    pso.RasterizerState.SlopeScaledDepthBias = 10.0f; 
    pso.RasterizerState.DepthBiasClamp = 0.01f;       

    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    pso.DepthStencilState.StencilEnable = FALSE;

    pso.NumRenderTargets = 0;
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleMask = UINT_MAX;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.SampleDesc.Count = 1;

    ThrowIfFailed(m_device->CreateGraphicsPipelineState(&pso,
        IID_PPV_ARGS(&m_shadowPSO)), "Create shadow PSO");
}

void D3D12App::TransitionShadowMap(ID3D12GraphicsCommandList* cmdList,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = m_shadowMap->GetDepthResource();
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cmdList->ResourceBarrier(1, &b);
}

void D3D12App::RenderShadowPass(ID3D12GraphicsCommandList* cmdList) {
    if (!m_shadowMap || !m_shadowPSO || !m_shadowRootSignature) return;

    if (m_objects.empty()) return;

    ID3D12Resource* shadowResource = m_shadowMap->GetDepthResource();
    if (!shadowResource) return;

    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = shadowResource;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cmdList->ResourceBarrier(1, &barrier);

    cmdList->SetPipelineState(m_shadowPSO.Get());
    cmdList->SetGraphicsRootSignature(m_shadowRootSignature.Get());

    D3D12_VIEWPORT shadowViewport = {
        0.0f, 0.0f,
        (float)ShadowMapSystem::SHADOW_MAP_SIZE,
        (float)ShadowMapSystem::SHADOW_MAP_SIZE,
        0.0f, 1.0f
    };
    D3D12_RECT shadowScissor = {
        0, 0,
        (LONG)ShadowMapSystem::SHADOW_MAP_SIZE,
        (LONG)ShadowMapSystem::SHADOW_MAP_SIZE
    };
    cmdList->RSSetViewports(1, &shadowViewport);
    cmdList->RSSetScissorRects(1, &shadowScissor);

    for (int cascade = 0; cascade < ShadowMapSystem::CASCADE_COUNT; ++cascade) {
        D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle = m_shadowMap->GetDSVForCascade(cascade);
        if (dsvHandle.ptr == 0) continue;

        cmdList->ClearDepthStencilView(dsvHandle, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        cmdList->OMSetRenderTargets(0, nullptr, FALSE, &dsvHandle);

        cmdList->SetGraphicsRootConstantBufferView(0,
            m_shadowMap->GetConstantBuffer(cascade)->GetGPUVirtualAddress());

        for (size_t i = 0; i < m_objects.size(); ++i) {
            const auto& obj = m_objects[i];
            if (obj.indexCount == 0 || !obj.vertexBuffer || !obj.indexBuffer) continue;

            if (i < kMaxObjects) {
                cmdList->SetGraphicsRootConstantBufferView(1,
                    m_constantBuffer[m_frameIndex][i]->GetGPUVirtualAddress());
            }

            cmdList->IASetVertexBuffers(0, 1, &obj.vbv);
            cmdList->IASetIndexBuffer(&obj.ibv);
            cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

            if (!obj.materialIndexCount.empty()) {
                for (size_t m = 0; m < obj.materialIndexCount.size(); ++m) {
                    if (obj.materialIndexCount[m] > 0) {
                        cmdList->DrawIndexedInstanced(
                            obj.materialIndexCount[m], 1, obj.materialStartIndex[m], 0, 0);
                    }
                }
            }
            else {
                cmdList->DrawIndexedInstanced(obj.indexCount, 1, 0, 0, 0);
            }
        }
    }


    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    cmdList->ResourceBarrier(1, &barrier);
}


void D3D12App::ToggleTAA() {
    if (!m_taa) return;

    m_taa->SetEnabled(!m_taa->IsEnabled());
    m_taa->InvalidateHistory();
    m_hasPrevFrame = false;

    char buf[64];
    sprintf_s(buf, "[TAA] %s\n", m_taa->IsEnabled() ? "ON" : "OFF");
    OutputDebugStringA(buf);
}

bool D3D12App::IsTAAEnabled() const {
    return m_taa && m_taa->IsEnabled();
}

void D3D12App::ToggleSuperSampling() {
    if (!m_taa) return;

    bool enabling = !m_taa->IsSuperSamplingEnabled();

    if (enabling && !m_taa->IsEnabled()) {
        m_taa->SetEnabled(true);
        OutputDebugStringA("[TAA] ON (auto, by H)\n");
    }

    m_taa->SetSuperSamplingEnabled(enabling);
    OutputDebugStringA(enabling
        ? "[TAA] Trail/SSAA ON\n"
        : "[TAA] Trail/SSAA OFF\n");
}

bool D3D12App::IsSuperSamplingEnabled() const {
    return m_taa && m_taa->IsSuperSamplingEnabled();
}


void D3D12App::ToggleTerrainAnim() {
    m_terrainAnimEnabled = !m_terrainAnimEnabled;
    OutputDebugStringA(m_terrainAnimEnabled
        ? "[Terrain] Anim ON\n"
        : "[Terrain] Anim OFF\n");
}

void D3D12App::UpdateSunFromYawPitch() {
    float cp = cosf(m_sunPitch);
    float sp = sinf(m_sunPitch);
    float cy = cosf(m_sunYaw);
    float sy = sinf(m_sunYaw);

    m_sunDirection.x = sy * cp;
    m_sunDirection.y = -sp;
    m_sunDirection.z = cy * cp;

    XMVECTOR v = XMVector3Normalize(XMLoadFloat3(&m_sunDirection));
    XMStoreFloat3(&m_sunDirection, v);

    m_atmosphereParams.sunDirection = m_sunDirection;
}

void D3D12App::ApplyAtmospherePreset(bool dirty) {
    if (dirty) {
        m_atmosphereParams.rayleighScale = 1.0f;
        m_atmosphereParams.mieScale = 12.0f;
        m_atmosphereParams.mieG = 0.90f;
        m_atmosphereParams.fogDensity = 20.0f;
        OutputDebugStringA("[Atmosphere] preset: DIRTY\n");
    }
    else {
        m_atmosphereParams.rayleighScale = 1.0f;
        m_atmosphereParams.mieScale = 0.5f;
        m_atmosphereParams.mieG = 0.76f;
        m_atmosphereParams.fogDensity = 1.0f;
        OutputDebugStringA("[Atmosphere] preset: CLEAN\n");
    }
}
void D3D12App::CollectShadowNodes(QuadNode* node, const XMFLOAT3& camera,
    std::vector<int>& indices) {
    if (!node) return;
    float dx = camera.x - node->center.x;
    float dy = camera.y - node->center.y;
    float dz = camera.z - node->center.z;
    float threshold = node->radius * (node->currentlySplit
        ? m_terrainConfig.mergeFactor : m_terrainConfig.splitFactor);
    if (!node->IsLeaf() && sqrtf(dx * dx + dy * dy + dz * dz) < threshold) {
        node->currentlySplit = true;
        for (auto* child : node->children) CollectShadowNodes(child, camera, indices);
    }
    else {
        node->currentlySplit = false;
        indices.push_back(node->meshIndex);
    }
}

void D3D12App::UpdateRTScene() {
    std::vector<int> indices;
    CollectShadowNodes(m_quadRoot, m_camera.GetPosition(), indices);
    for (UINT i = m_terrainMeshCount; i < m_objects.size(); ++i) indices.push_back((int)i);
    std::vector<D3D12_RAYTRACING_INSTANCE_DESC> instances;
    for (int i : indices) {
        if (i < 0 || i >= (int)m_rtBlasByObject.size() || m_rtBlasByObject[i] < 0) continue;
        XMMATRIX world = XMLoadFloat4x4(&m_objects[i].world);
        if ((UINT)i < m_terrainMeshCount && m_terrainAnimEnabled) {
            float scale = 1.0f + 0.15f * sinf(m_totalTime * 0.5f);
            float offset = 250.0f * sinf(m_totalTime * 0.3f);
            world = XMMatrixScaling(1, scale, 1) * XMMatrixTranslation(0, offset, 0) * world;
        }

        XMFLOAT4X4 transposed;
        XMStoreFloat4x4(&transposed, XMMatrixTranspose(world));
        D3D12_RAYTRACING_INSTANCE_DESC inst = {};
        memcpy(inst.Transform, &transposed, sizeof(inst.Transform));
        inst.InstanceID = (UINT)i;
        inst.InstanceMask = 0xff;
        inst.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
        inst.AccelerationStructure = m_rtShadows->GetBLASAddress(m_rtBlasByObject[i]);
        instances.push_back(inst);
    }
    bool changed = instances.size() != m_rtPreviousInstances.size() ||
        (!instances.empty() && memcmp(instances.data(), m_rtPreviousInstances.data(),
            instances.size() * sizeof(instances[0])) != 0);
    if (!changed) return;
    if (!m_rtShadows->BuildTLAS(m_commandList.Get(), instances))
        throw std::runtime_error("RT TLAS build failed");
    if (m_taa) m_taa->InvalidateHistory();
    m_rtPreviousInstances = std::move(instances);
}
