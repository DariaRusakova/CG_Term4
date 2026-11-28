#include "MeshPipeline.h"
#include "../Shaders/DeferredGeometryPass.h"
#include <dxcapi.h>
#include <string>
#include <cstring>
#include <stdexcept>
using Microsoft::WRL::ComPtr;
namespace {
const char* meshShader = R"(
cbuffer Scene : register(b0) { float4x4 wvp; float4x4 world; float4x4 prevWvp; float2 scale; float2 offset; float4 material; float4 terrain; float2 invRes; float2 padding; };
cbuffer Options : register(b1) { uint baseMeshlet; uint debugColor; };
struct Vertex { float3 position; float3 normal; float2 uv; };
struct Meshlet { uint vertexOffset; uint vertexCount; uint triangleOffset; uint triangleCount; };
StructuredBuffer<Vertex> vertices : register(t5);
StructuredBuffer<Meshlet> meshlets : register(t6);
StructuredBuffer<uint> uniqueVertices : register(t7);
StructuredBuffer<uint> triangles : register(t8);
struct Output { float4 position : SV_POSITION; float4 prevPosition : TEXCOORD3; float3 worldPos : TEXCOORD0; float3 normal : TEXCOORD1; float2 texcoord : TEXCOORD2; nointerpolation float3 color : TEXCOORD4; };
[outputtopology("triangle")]
[numthreads(128, 1, 1)]
void main(uint3 group : SV_GroupID, uint tid : SV_GroupIndex, out vertices Output v[64], out indices uint3 tris[126]) {
    uint id = baseMeshlet + group.x;
    Meshlet m = meshlets[id];
    SetMeshOutputCounts(m.vertexCount, m.triangleCount);
    if (tid < m.vertexCount) {
        Vertex src = vertices[uniqueVertices[m.vertexOffset + tid]];
        float4 p = float4(src.position, 1);
        v[tid].position = mul(p, wvp); v[tid].prevPosition = mul(p, prevWvp);
        v[tid].worldPos = mul(p, world).xyz; v[tid].normal = mul(float4(src.normal, 0), world).xyz;
        v[tid].texcoord = src.uv * scale + offset;
        uint h = id * 1664525u + 1013904223u;
        v[tid].color = debugColor != 0 ? 0.25 + 0.75 * float3((h & 255), ((h >> 8) & 255), ((h >> 16) & 255)) / 255.0 : 1.0;
    }
    if (tid < m.triangleCount) { uint p = triangles[m.triangleOffset + tid]; tris[tid] = uint3(p & 255, (p >> 8) & 255, (p >> 16) & 255); }
})";
ComPtr<IDxcBlob> Compile(const char* text, const wchar_t* profile) {
    ComPtr<IDxcLibrary> lib; ComPtr<IDxcCompiler> compiler; ComPtr<IDxcBlobEncoding> src; ComPtr<IDxcOperationResult> result; ComPtr<IDxcBlob> blob;
    if (FAILED(DxcCreateInstance(CLSID_DxcLibrary, IID_PPV_ARGS(&lib))) || FAILED(DxcCreateInstance(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler))) || FAILED(lib->CreateBlobWithEncodingFromPinned(text, (UINT32)strlen(text), CP_UTF8, &src)) || FAILED(compiler->Compile(src.Get(), L"mesh.hlsl", L"main", profile, nullptr, 0, nullptr, 0, nullptr, &result))) return nullptr;
    HRESULT status; result->GetStatus(&status);
    if (FAILED(status)) { ComPtr<IDxcBlobEncoding> error; result->GetErrorBuffer(&error); if (error) OutputDebugStringA((char*)error->GetBufferPointer()); return nullptr; }
    result->GetResult(&blob); return blob;
}
template<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, typename T> struct alignas(void*) Subobject { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type; T value{}; };
struct Stream {
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> root;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> ms;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC> blend;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT> mask;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> raster;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depth;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE> topology;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> targets;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> depthFormat;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC> sample;
};
template<typename T> void UploadBuffer(ID3D12Device* d, const std::vector<T>& data, ComPtr<ID3D12Resource>& out) {
    D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC desc{}; desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; desc.Width = data.size()*sizeof(T); desc.Height = 1; desc.DepthOrArraySize = 1; desc.MipLevels = 1; desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(d->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&out)))) throw std::runtime_error("Meshlet buffer allocation failed");
    void* ptr = nullptr; if (FAILED(out->Map(0, nullptr, &ptr))) throw std::runtime_error("Meshlet buffer map failed");
    memcpy(ptr, data.data(), data.size()*sizeof(T)); out->Unmap(0, nullptr);
}
}
bool MeshPipeline::Initialize(ID3D12Device* device) {
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 options{}; ComPtr<ID3D12Device2> device2;
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options, sizeof(options))) || options.MeshShaderTier == D3D12_MESH_SHADER_TIER_NOT_SUPPORTED || FAILED(device->QueryInterface(IID_PPV_ARGS(&device2)))) return false;
    D3D12_DESCRIPTOR_RANGE range{}; range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; range.NumDescriptors = 5; range.BaseShaderRegister = 0;
    D3D12_ROOT_PARAMETER p[7]{};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p[0].Descriptor.ShaderRegister = 0;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL; p[1].DescriptorTable = {1, &range};
    for (UINT i = 0; i < 4; ++i) { p[2+i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; p[2+i].Descriptor.ShaderRegister = 5+i; p[2+i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL; }
    p[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; p[6].Constants = {1, 0, 2};
    D3D12_STATIC_SAMPLER_DESC sampler{}; sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR; sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP; sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC root{}; root.NumParameters = 7; root.pParameters = p; root.NumStaticSamplers = 1; root.pStaticSamplers = &sampler;
    ComPtr<ID3DBlob> signature, error;
    if (FAILED(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, &signature, &error))) { if (error) OutputDebugStringA((char*)error->GetBufferPointer()); return false; }
    if (FAILED(device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(), IID_PPV_ARGS(&m_root)))) return false;
    std::string ps = Shaders::GeometryPS;
    auto pos = ps.find("float2 texcoord     : TEXCOORD2;");
    if (pos == std::string::npos) return false;
    pos += strlen("float2 texcoord     : TEXCOORD2;"); ps.insert(pos, " nointerpolation float3 color : TEXCOORD4;");
    pos = ps.find("texColor.rgb * tint"); if (pos == std::string::npos) return false; ps.replace(pos, strlen("texColor.rgb * tint"), "texColor.rgb * tint * input.color");
    auto ms = Compile(meshShader, L"ms_6_5"); auto pixel = Compile(ps.c_str(), L"ps_6_0"); if (!ms || !pixel) return false;
    Stream s{}; s.root.value = m_root.Get(); s.ms.value = {ms->GetBufferPointer(), ms->GetBufferSize()}; s.ps.value = {pixel->GetBufferPointer(), pixel->GetBufferSize()};
    for (auto& rt : s.blend.value.RenderTarget) rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    s.mask.value = UINT_MAX; s.raster.value.FillMode = D3D12_FILL_MODE_SOLID; s.raster.value.CullMode = D3D12_CULL_MODE_BACK; s.raster.value.DepthClipEnable = TRUE;
    s.depth.value.DepthEnable = TRUE; s.depth.value.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL; s.depth.value.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    s.topology.value = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; s.targets.value.NumRenderTargets = 5;
    DXGI_FORMAT formats[] = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R16G16_FLOAT};
    memcpy(s.targets.value.RTFormats, formats, sizeof(formats)); s.depthFormat.value = DXGI_FORMAT_D32_FLOAT; s.sample.value.Count = 1;
    D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(s), &s};
    HRESULT hr = device2->CreatePipelineState(&desc, IID_PPV_ARGS(&m_pso)); if (FAILED(hr)) { OutputDebugStringA("[Mesh] PSO creation failed\n"); return false; } return true;
}
void MeshPipeline::Upload(ID3D12Device* device, const MeshletData& data) {
    if (data.meshlets.empty()) return; m_count = (UINT)data.meshlets.size();
    UploadBuffer(device, data.meshlets, m_meshlets); UploadBuffer(device, data.vertices, m_vertices); UploadBuffer(device, data.triangles, m_triangles);
}
void MeshPipeline::Draw(ID3D12GraphicsCommandList* list, ID3D12Resource* vertices, D3D12_GPU_VIRTUAL_ADDRESS constants, D3D12_GPU_DESCRIPTOR_HANDLE texture, bool colors) {
    ComPtr<ID3D12GraphicsCommandList6> cmd; if (FAILED(list->QueryInterface(IID_PPV_ARGS(&cmd)))) return;
    cmd->SetPipelineState(m_pso.Get()); cmd->SetGraphicsRootSignature(m_root.Get()); cmd->SetGraphicsRootConstantBufferView(0, constants); cmd->SetGraphicsRootDescriptorTable(1, texture);
    cmd->SetGraphicsRootShaderResourceView(2, vertices->GetGPUVirtualAddress()); cmd->SetGraphicsRootShaderResourceView(3, m_meshlets->GetGPUVirtualAddress()); cmd->SetGraphicsRootShaderResourceView(4, m_vertices->GetGPUVirtualAddress()); cmd->SetGraphicsRootShaderResourceView(5, m_triangles->GetGPUVirtualAddress());
    for (UINT base = 0; base < m_count; base += 65535) { UINT constants2[] = {base, colors ? 1u : 0u}; cmd->SetGraphicsRoot32BitConstants(6, 2, constants2, 0); cmd->DispatchMesh((std::min)(65535u, m_count-base), 1, 1); }
}
