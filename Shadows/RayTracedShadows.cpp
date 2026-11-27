#include "RayTracedShadows.h"
#include <dxcapi.h>
#include <d3d12.h>
#include <stdexcept>
#include <cstdio>
#include <cstring>
#include <windows.h>

using namespace DirectX;
using Microsoft::WRL::ComPtr;


static const char* kRayGenSource = R"(
RWTexture2D<float2> g_Output : register(u0);
Texture2D<float4> g_WorldPos  : register(t0);
Texture2D<float4> g_Normal    : register(t1);
RaytracingAccelerationStructure Scene : register(t2, space0);

struct RayPayload {
    float visible;
    float t;
};

cbuffer RTShadowCB : register(b0) {
    float4x4 invViewProj;
    float4   cameraPos;
    float4   sunDirection;   // normalize(-m_sunDirection), «на солнце»
    float4   params;         // x=angularRadiusRad, y=tMax, z=mode(0/1/2), w=frameIndex
    float4   resolution;     // xy = W,H
    float4   bias;           // x=surfaceBias, y=normalBias
    float4   sunIntensity;   // x=sunIntensity, y=seed
    float4   _pad[6];
};

static const float PI = 3.14159265;

float Hash(uint x) {
    x = ((x >> 16) ^ x) * 0x45d9f3b;
    x = ((x >> 16) ^ x) * 0x45d9f3b;
    x = (x >> 16) ^ x;
    return float(x) / 4294967295.0;
}

float2 Hash2(uint2 p, uint frame) {
    uint s = (p.x * 1973u) + (p.y * 9277u) + (frame * 26699u);
    return float2(Hash(s), Hash(s ^ 0xDEADBEEF));
}

float3 SampleCone(float3 axis, float cosHalfAngle, float2 rnd) {
    float cosTheta = lerp(cosHalfAngle, 1.0, rnd.x);
    float sinTheta = sqrt(saturate(1.0 - cosTheta * cosTheta));
    float phi = 2.0 * PI * rnd.y;

    float3 up = abs(axis.y) < 0.99 ? float3(0, 1, 0) : float3(1, 0, 0);
    float3 T = normalize(cross(up, axis));
    float3 B = cross(axis, T);

    return normalize(T * (sinTheta * cos(phi)) + B * (sinTheta * sin(phi)) + axis * cosTheta);
}

[shader("raygeneration")]
void RayGen() {
    uint2 pix = DispatchRaysIndex().xy;
    uint2 total = DispatchRaysDimensions().xy;
    if (pix.x >= (uint)resolution.x || pix.y >= (uint)resolution.y) return;

    // --- Читаем worldPos и normal из GBuffer ---
    // GBuffer пишет в worldPos.a = 1 для геометрии, 0 для фона.
    float4 wp = g_WorldPos.Load(int3(pix, 0));
    if (wp.w < 0.5) {
        // Небо: теней нет
        g_Output[pix] = float2(1.0, 0.0);
        return;
    }

    float4 np = g_Normal.Load(int3(pix, 0));
    float3 N = normalize(np.xyz * 2.0 - 1.0);
    float3 worldPos = wp.xyz;

    // --- Параметры ---
    float3 sunDir      = normalize(sunDirection.xyz);
    uint   mode        = (uint)params.z;
    float  tMax        = params.y;
    float  angularRad  = params.x;
    uint   frameIdx    = (uint)params.w;

    // Bias: сдвигаем origin вдоль нормали, чтобы не пересечь свою же поверхность
    float3 origin = worldPos + N * bias.y + sunDir * bias.x;

    RayDesc ray;
    ray.Origin    = origin;
    ray.TMin      = bias.x;
    ray.TMax      = tMax;

    float visibility = 1.0;
    float distToOccluder = 0.0;

    if (mode == 1) {
        // HARD: 1 луч
        ray.Direction = sunDir;
        RayPayload p;
        p.visible = 1.0;
        p.t = 0.0;
        TraceRay(Scene, RAY_FLAG_NONE, 0xFF, 0, 1, 0, ray, p);
        visibility = p.visible;
        distToOccluder = p.t;
    } else if (mode == 2) {
        // SOFT: stratified cone samples
        float cosHalfAngle = cos(angularRad);
        float sum = 0.0;
        float closestT = 1e30;
        const int kRays = 16;
        for (int i = 0; i < kRays; ++i) {
            float2 rotation = Hash2(pix, frameIdx);
            float2 rnd = float2((float(i) + rotation.x) / float(kRays),
                frac(float(i) * 0.61803398875 + rotation.y));
            float3 rd = SampleCone(sunDir, cosHalfAngle, rnd);
            ray.Direction = rd;
            RayPayload p;
            p.visible = 1.0;
            p.t = 0.0;
            TraceRay(Scene, RAY_FLAG_NONE, 0xFF, 0, 1, 0, ray, p);
            sum += p.visible;
            if (p.visible < 0.5) closestT = min(closestT, p.t);
        }
        visibility = sum / float(kRays);
        distToOccluder = (closestT < 1e29) ? closestT : 0.0;
    }

    // Cone sampling already gives a contact-hardening penumbra. Store its world
    // footprint for the geometry-aware spatial noise filter in the lighting pass.
    g_Output[pix] = float2(visibility, tan(angularRad) * distToOccluder);
}

[shader("miss")]
void Miss(inout RayPayload payload) {
    payload.visible = 1.0;
    payload.t = 0.0;
}

[shader("closesthit")]
void ClosestHit(inout RayPayload payload, in BuiltInTriangleIntersectionAttributes attr) {
    payload.visible = 0.0;
    payload.t = RayTCurrent();
}
)";


RayTracedShadows::RayTracedShadows() {}
RayTracedShadows::~RayTracedShadows() { Shutdown(); }

bool RayTracedShadows::IsSupported(ID3D12Device* device) const {
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts = {};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opts, sizeof(opts)))) return false;
    return opts.RaytracingTier >= D3D12_RAYTRACING_TIER_1_0;
}

bool RayTracedShadows::CompileDXC(const char* source, const wchar_t* entry, const wchar_t* target, IDxcBlob** out) {
    ComPtr<IDxcLibrary> lib;
    ComPtr<IDxcCompiler> comp;
    if (FAILED(DxcCreateInstance(CLSID_DxcLibrary, IID_PPV_ARGS(&lib)))) return false;
    if (FAILED(DxcCreateInstance(CLSID_DxcCompiler, IID_PPV_ARGS(&comp)))) return false;

    ComPtr<IDxcBlobEncoding> src;
    if (FAILED(lib->CreateBlobWithEncodingFromPinned(source, (UINT32)strlen(source), CP_UTF8, &src))) return false;

    ComPtr<IDxcOperationResult> result;
    HRESULT hr = comp->Compile(src.Get(), L"rt.hlsl", entry, target, nullptr, 0, nullptr, 0, nullptr, &result);
    if (FAILED(hr)) return false;

    HRESULT status;
    result->GetStatus(&status);
    if (FAILED(status)) {
        ComPtr<IDxcBlobEncoding> err;
        result->GetErrorBuffer(&err);
        if (err) OutputDebugStringA((char*)err->GetBufferPointer());
        return false;
    }
    result->GetResult(out);
    return true;
}

bool RayTracedShadows::CreateDevice5(ID3D12Device* device) {
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&m_device5)))) return false;
    return true;
}

bool RayTracedShadows::CreateGlobalRootSignature() {
    D3D12_ROOT_PARAMETER params[4] = {};

    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_DESCRIPTOR_RANGE srvRange = {};
    srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors = 2;
    srvRange.BaseShaderRegister = 0;
    srvRange.RegisterSpace = 0;
    srvRange.OffsetInDescriptorsFromTableStart = 0;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &srvRange;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_DESCRIPTOR_RANGE uavRange = {};
    uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uavRange.NumDescriptors = 1;
    uavRange.BaseShaderRegister = 0;
    uavRange.OffsetInDescriptorsFromTableStart = 0;

    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1;
    params[2].DescriptorTable.pDescriptorRanges = &uavRange;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[3].Descriptor.ShaderRegister = 2;   
    params[3].Descriptor.RegisterSpace = 0;
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC desc = {};
    desc.NumParameters = 4;
    desc.pParameters = params;
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3DBlob> sig, err;
    HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (FAILED(hr)) { if (err) OutputDebugStringA((char*)err->GetBufferPointer()); return false; }
    if (FAILED(m_device5->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&m_globalRootSig)))) return false;
    return true;
}

bool RayTracedShadows::CreateRTPSO() {
    ComPtr<IDxcBlob> lib;
    if (!CompileDXC(kRayGenSource, L"", L"lib_6_3", &lib)) {
        OutputDebugStringA("[RT] Failed to compile lib_6_3\n");
        return false;
    }

    D3D12_EXPORT_DESC exports[3] = {};
    exports[0].Name = L"RayGen";
    exports[1].Name = L"Miss";
    exports[2].Name = L"ClosestHit";

    D3D12_DXIL_LIBRARY_DESC dxilLib = {};
    dxilLib.DXILLibrary.pShaderBytecode = lib->GetBufferPointer();
    dxilLib.DXILLibrary.BytecodeLength = lib->GetBufferSize();
    dxilLib.NumExports = 3;
    dxilLib.pExports = exports;

    D3D12_RAYTRACING_SHADER_CONFIG shaderCfg = {};
    shaderCfg.MaxPayloadSizeInBytes = 8;  
    shaderCfg.MaxAttributeSizeInBytes = 8; 

    D3D12_GLOBAL_ROOT_SIGNATURE globalRS = {};
    globalRS.pGlobalRootSignature = m_globalRootSig.Get();

    D3D12_HIT_GROUP_DESC hitGroup = {};
    hitGroup.HitGroupExport = L"HitGroup";
    hitGroup.Type = D3D12_HIT_GROUP_TYPE_TRIANGLES;
    hitGroup.ClosestHitShaderImport = L"ClosestHit";

    D3D12_STATE_SUBOBJECT subobjects[6] = {};
    subobjects[0].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY;
    subobjects[0].pDesc = &dxilLib;
    subobjects[1].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG;
    subobjects[1].pDesc = &shaderCfg;
    subobjects[2].Type = D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE;
    subobjects[2].pDesc = &globalRS;
    subobjects[3].Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP;
    subobjects[3].pDesc = &hitGroup;

    D3D12_RAYTRACING_PIPELINE_CONFIG pipelineCfg = {};
    pipelineCfg.MaxTraceRecursionDepth = 1;

    subobjects[4].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG;
    subobjects[4].pDesc = &pipelineCfg;

    D3D12_STATE_OBJECT_DESC soDesc = {};
    soDesc.Type = D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE;
    soDesc.NumSubobjects = 5;
    soDesc.pSubobjects = subobjects;

    if (FAILED(m_device5->CreateStateObject(&soDesc, IID_PPV_ARGS(&m_rtpso)))) return false;
    if (FAILED(m_rtpso->QueryInterface(IID_PPV_ARGS(&m_rtpsoProps)))) return false;
    return true;
}

bool RayTracedShadows::CreateSBT() {
    void* rgId = m_rtpsoProps->GetShaderIdentifier(L"RayGen");
    void* msId = m_rtpsoProps->GetShaderIdentifier(L"Miss");
    void* hgId = m_rtpsoProps->GetShaderIdentifier(L"HitGroup");
    if (!rgId || !msId || !hgId) return false;

    const UINT shaderIdSize = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
    const UINT recordSize = 64;
    const UINT totalSize = recordSize * 3;

    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = totalSize; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(m_device5->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_sbt)))) return false;

    uint8_t* data = nullptr;
    if (FAILED(m_sbt->Map(0, nullptr, (void**)&data))) return false;
    memcpy(data + 0 * recordSize, rgId, shaderIdSize);
    memcpy(data + 1 * recordSize, msId, shaderIdSize);
    memcpy(data + 2 * recordSize, hgId, shaderIdSize);

    D3D12_GPU_VIRTUAL_ADDRESS base = m_sbt->GetGPUVirtualAddress();
    m_sbtRayGenVA = base + 0 * recordSize;
    m_sbtMissVA = base + 1 * recordSize;
    m_sbtHitVA = base + 2 * recordSize;
    return true;
}

bool RayTracedShadows::CreateConstantBuffer() {
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = sizeof(RTShadowCB); rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(m_device5->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_rtcb)))) return false;
    if (FAILED(m_rtcb->Map(0, nullptr, &m_rtcbData))) return false;
    return true;
}

bool RayTracedShadows::CreateOutputTexture(ID3D12Device* device) {
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = m_width; rd.Height = m_height;
    rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R32G32_FLOAT;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&m_outputTexture)))) return false;

    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 1;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_outputHeap)))) return false;

    m_outputSRVCPU = m_outputHeap->GetCPUDescriptorHandleForHeapStart();
    m_outputSRVGPU = m_outputHeap->GetGPUDescriptorHandleForHeapStart();

    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32G32_FLOAT;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(m_outputTexture.Get(), &sd, m_outputSRVCPU);

    D3D12_DESCRIPTOR_HEAP_DESC uhd = {};
    uhd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    uhd.NumDescriptors = 1;
    uhd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&uhd, IID_PPV_ARGS(&m_uavHeap)))) return false;

    m_outputUAVCPU = m_uavHeap->GetCPUDescriptorHandleForHeapStart();
    m_outputUAVGPU = m_uavHeap->GetGPUDescriptorHandleForHeapStart();

    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R32G32_FLOAT;
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(m_outputTexture.Get(), nullptr, &ud, m_outputUAVCPU);

    return true;
}

bool RayTracedShadows::Initialize(ID3D12Device* device, ID3D12GraphicsCommandList* cmdList, UINT width, UINT height) {
    m_width = width;
    m_height = height;
    if (!IsSupported(device)) { OutputDebugStringA("[RT] DXR not supported\n"); return false; }
    if (!CreateDevice5(device)) return false;
    if (!CreateGlobalRootSignature()) return false;
    if (!CreateRTPSO()) return false;
    if (!CreateSBT()) return false;
    if (!CreateConstantBuffer()) return false;
    if (!CreateOutputTexture(device)) return false;

    if (FAILED(cmdList->QueryInterface(IID_PPV_ARGS(&m_cmdList4)))) return false;

    m_initialized = true;
    m_supported = true;
    OutputDebugStringA("[RT] RayTracedShadows initialized\n");
    return true;
}

bool RayTracedShadows::BuildBLAS(ID3D12GraphicsCommandList* cmdList,
    ID3D12Resource* vb, UINT vc, UINT stride,
    ID3D12Resource* ib, UINT ic) {


    if (!m_supported) return false;

    if (!vb || !ib) {
        OutputDebugStringA("[RT] BuildBLAS: vb or ib is nullptr!\n");
        return false;
    }
    if (vc == 0 || ic == 0) {
        OutputDebugStringA("[RT] BuildBLAS: vc or ic is zero!\n");
        return false;
    }
    if (vb->GetGPUVirtualAddress() == 0) {
        OutputDebugStringA("[RT] BuildBLAS: vb GPUVirtualAddress == 0!\n");
        return false;
    }
    if (ib->GetGPUVirtualAddress() == 0) {
        OutputDebugStringA("[RT] BuildBLAS: ib GPUVirtualAddress == 0!\n");
        return false;
    }

    D3D12_RAYTRACING_GEOMETRY_DESC geo = {};
    geo.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    geo.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
    geo.Triangles.VertexBuffer.StartAddress = vb->GetGPUVirtualAddress();
    geo.Triangles.VertexBuffer.StrideInBytes = stride;
    geo.Triangles.VertexCount = vc;
    geo.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
    geo.Triangles.IndexBuffer = ib->GetGPUVirtualAddress();
    geo.Triangles.IndexCount = ic;
    geo.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
    geo.Triangles.Transform3x4 = 0;

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
    inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    inputs.NumDescs = 1;
    inputs.pGeometryDescs = &geo;


    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
    m_device5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);

    if (info.ResultDataMaxSizeInBytes == 0) return false;

    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = info.ResultDataMaxSizeInBytes; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;


    ComPtr<ID3D12Resource> blas;
    if (FAILED(m_device5->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, nullptr, IID_PPV_ARGS(&blas)))) return false;



    D3D12_HEAP_PROPERTIES shp = {}; shp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC srd = rd;
    srd.Width = info.ScratchDataSizeInBytes;
    srd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> scratch;
    if (FAILED(m_device5->CreateCommittedResource(&shp, D3D12_HEAP_FLAG_NONE, &srd,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&scratch)))) return false;

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build = {};
    build.Inputs = inputs;
    build.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
    build.DestAccelerationStructureData = blas->GetGPUVirtualAddress();

    ComPtr<ID3D12GraphicsCommandList4> cl4;
    if (FAILED(cmdList->QueryInterface(IID_PPV_ARGS(&cl4)))) return false;
    cl4->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = blas.Get();
    cmdList->ResourceBarrier(1, &b);


    m_blasResources.push_back(blas);
    m_blasScratch.push_back(scratch);
    m_blasAddresses.push_back(blas->GetGPUVirtualAddress());

    return true;
}

bool RayTracedShadows::BuildTLAS(ID3D12GraphicsCommandList* cmdList,
    const std::vector<D3D12_RAYTRACING_INSTANCE_DESC>& instances) {


    if (!m_supported || instances.empty()) return false;

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
    inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE |
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
    inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    inputs.NumDescs = (UINT)instances.size();

    D3D12_HEAP_PROPERTIES uhp = {}; uhp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC urd = {};
    urd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    urd.Width = sizeof(D3D12_RAYTRACING_INSTANCE_DESC) * instances.size();
    urd.Height = 1; urd.DepthOrArraySize = 1; urd.MipLevels = 1;
    urd.Format = DXGI_FORMAT_UNKNOWN; urd.SampleDesc.Count = 1;
    urd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    if (!m_tlasInstanceBuffer || m_tlasInstanceBuffer->GetDesc().Width < urd.Width) {
        m_tlasInstanceBuffer.Reset();
        if (FAILED(m_device5->CreateCommittedResource(&uhp, D3D12_HEAP_FLAG_NONE, &urd,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_tlasInstanceBuffer)))) return false;
    }

    void* data = nullptr;
    if (FAILED(m_tlasInstanceBuffer->Map(0, nullptr, &data))) return false;
    memcpy(data, instances.data(), urd.Width);
    m_tlasInstanceBuffer->Unmap(0, nullptr);
    inputs.InstanceDescs = m_tlasInstanceBuffer->GetGPUVirtualAddress();

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
    m_device5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);

    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = info.ResultDataMaxSizeInBytes; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (!info.ResultDataMaxSizeInBytes) return false;
    if (!m_tlasResource || m_tlasResource->GetDesc().Width < rd.Width) {
        m_tlasResource.Reset();
        if (FAILED(m_device5->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, nullptr, IID_PPV_ARGS(&m_tlasResource)))) return false;
    }

    D3D12_RESOURCE_DESC srd = rd; srd.Width = info.ScratchDataSizeInBytes;
    if (!m_tlasScratch || m_tlasScratch->GetDesc().Width < srd.Width) {
        m_tlasScratch.Reset();
        if (FAILED(m_device5->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &srd,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&m_tlasScratch)))) return false;
    }

    D3D12_RESOURCE_BARRIER previous = {};
    previous.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    previous.UAV.pResource = m_tlasResource.Get();
    cmdList->ResourceBarrier(1, &previous);

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build = {};
    build.Inputs = inputs;
    build.ScratchAccelerationStructureData = m_tlasScratch->GetGPUVirtualAddress();
    build.DestAccelerationStructureData = m_tlasResource->GetGPUVirtualAddress();

    ComPtr<ID3D12GraphicsCommandList4> cl4;
    if (FAILED(cmdList->QueryInterface(IID_PPV_ARGS(&cl4)))) return false;
    cl4->BuildRaytracingAccelerationStructure(&build, 0, nullptr);

    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = m_tlasResource.Get();
    cmdList->ResourceBarrier(1, &b);

    m_tlasAddress = m_tlasResource->GetGPUVirtualAddress();
    return true;
}

void RayTracedShadows::UpdateParams(const XMFLOAT3& sunDirection, const XMFLOAT3& cameraPos,
    const XMMATRIX& invViewProj, float sunIntensity,
    float angularRadiusDeg, RTShadowMode mode, UINT frameIndex) {
    if (!m_rtcbData) return;
    RTShadowCB cb = {};
    XMStoreFloat4x4(&cb.invViewProj, invViewProj);
    cb.cameraPos = XMFLOAT4(cameraPos.x, cameraPos.y, cameraPos.z, 0);

    XMFLOAT3 on = { -sunDirection.x, -sunDirection.y, -sunDirection.z };
    cb.sunDirection = XMFLOAT4(on.x, on.y, on.z, 0);
    cb.params = XMFLOAT4(angularRadiusDeg * (XM_PI / 180.0f), 10000.0f, (float)(int)mode, (float)frameIndex);
    cb.resolution = XMFLOAT4((float)m_width, (float)m_height, 0, 0);
    cb.bias = XMFLOAT4(0.01f, 0.03f, 0, 0);
    cb.sunIntensity = XMFLOAT4(sunIntensity, (float)(frameIndex * 0.618f), 0, 0);
    memcpy(m_rtcbData, &cb, sizeof(cb));
}

void RayTracedShadows::DispatchRays(ID3D12GraphicsCommandList* cmdList) {
    if (!m_supported || !m_initialized) return;
    if (m_mode == RTShadowMode::Off) return;
    if (!m_tlasAddress || !m_gbufferHeap) return;

    ComPtr<ID3D12GraphicsCommandList4> cl4;
    if (FAILED(cmdList->QueryInterface(IID_PPV_ARGS(&cl4)))) return;

    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = m_outputTexture.Get();
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cmdList->ResourceBarrier(1, &b);


    cl4->SetPipelineState1(m_rtpso.Get());
    cl4->SetComputeRootSignature(m_globalRootSig.Get());

    cl4->SetComputeRootConstantBufferView(0, m_rtcb->GetGPUVirtualAddress());

    ID3D12DescriptorHeap* heaps[] = { m_gbufferHeap };
    cmdList->SetDescriptorHeaps(1, heaps);

    UINT srvSize = m_device5->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    {
        D3D12_GPU_DESCRIPTOR_HANDLE gbBase =
            m_gbufferHeap->GetGPUDescriptorHandleForHeapStart();
        gbBase.ptr += (UINT64)srvSize;
        cl4->SetComputeRootDescriptorTable(1, gbBase);
    }

    {
        D3D12_GPU_DESCRIPTOR_HANDLE uavBase =
            m_gbufferHeap->GetGPUDescriptorHandleForHeapStart();
        uavBase.ptr += (UINT64)(m_gbufferUavSlot * srvSize);
        cl4->SetComputeRootDescriptorTable(2, uavBase);
    }

    cl4->SetComputeRootShaderResourceView(3, m_tlasAddress);

    D3D12_DISPATCH_RAYS_DESC d = {};
    d.RayGenerationShaderRecord.StartAddress = m_sbtRayGenVA;
    d.RayGenerationShaderRecord.SizeInBytes = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;

    d.MissShaderTable.StartAddress = m_sbtMissVA;
    d.MissShaderTable.SizeInBytes = 64;  
    d.MissShaderTable.StrideInBytes = 64;

    d.HitGroupTable.StartAddress = m_sbtHitVA;
    d.HitGroupTable.SizeInBytes = 64;   
    d.HitGroupTable.StrideInBytes = 64;

    d.Width = m_width;
    d.Height = m_height;
    d.Depth = 1;
    cl4->DispatchRays(&d);

    b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    cmdList->ResourceBarrier(1, &b);
}

void RayTracedShadows::TransitionOutput(ID3D12GraphicsCommandList* cmdList,
    D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = m_outputTexture.Get();
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cmdList->ResourceBarrier(1, &b);
}

void RayTracedShadows::Shutdown() {
    for (auto& b : m_blasResources) b.Reset();
    m_blasAddresses.clear();
    m_tlasResource.Reset();
    m_tlasInstanceBuffer.Reset();
    m_tlasScratch.Reset();
    m_sbt.Reset();
    m_rtpso.Reset();
    m_rtpsoProps.Reset();
    m_globalRootSig.Reset();
    m_rtcb.Reset();
    m_outputTexture.Reset();
    m_outputHeap.Reset();
    m_uavHeap.Reset();
    m_device5.Reset();
    m_cmdList4.Reset();
    m_initialized = false;
    m_blasScratch.clear();
}