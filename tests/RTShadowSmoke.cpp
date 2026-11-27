// A real DXR regression test, with no window or camera-frustum dependency.
#include "Shadows/RayTracedShadows.h"
#include "Rendering/RenderingSystem.h"
#include "D3D12App.h"
#include <DirectXPackedVector.h>
#include "libs/d3dx12.h"
#include <dxgi1_6.h>
#include <d3d12sdklayers.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>

using Microsoft::WRL::ComPtr;
using namespace DirectX;
static void Check(HRESULT hr) { if (FAILED(hr)) throw std::runtime_error("D3D12 operation failed"); }
static void Require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }

int main() {
    setvbuf(stdout,nullptr,_IONBF,0);
    try {
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
        ComPtr<IDXGIFactory4> factory;
        Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
        ComPtr<ID3D12Device> device;
        RayTracedShadows rt;
        for (UINT i=0;;++i) {
            ComPtr<IDXGIAdapter1> adapter;
            if (factory->EnumAdapters1(i,&adapter)==DXGI_ERROR_NOT_FOUND) break;
            if (SUCCEEDED(D3D12CreateDevice(adapter.Get(),D3D_FEATURE_LEVEL_12_0,IID_PPV_ARGS(&device)))
                && rt.IsSupported(device.Get())) {
                DXGI_ADAPTER_DESC1 desc={}; adapter->GetDesc1(&desc);
                std::printf("DXR adapter: %ls\n",desc.Description); break;
            }
            device.Reset();
        }
        if (!device) { std::puts("SKIP: no DXR-capable GPU"); return 77; }
        ComPtr<ID3D12InfoQueue> info;
        device.As(&info);
        // Also compile and create the production lighting/denoising pipelines.
        RenderingSystem renderer;
        renderer.Initialize(device.Get(),128,64);
        TAASystem taa;
        taa.Initialize(device.Get(),128,64);
        ComPtr<ID3D12CommandQueue> queue;
        D3D12_COMMAND_QUEUE_DESC qd={};
        Check(device->CreateCommandQueue(&qd,IID_PPV_ARGS(&queue)));
        ComPtr<ID3D12CommandAllocator> allocator;
        Check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&allocator)));
        ComPtr<ID3D12GraphicsCommandList> cmd;
        Check(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,allocator.Get(),nullptr,IID_PPV_ARGS(&cmd)));
        ComPtr<ID3D12Fence> fence;
        Check(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)));
        HANDLE event=CreateEvent(nullptr,FALSE,FALSE,nullptr);
        UINT64 serial=0;
        auto submit=[&]() {
            Check(cmd->Close()); ID3D12CommandList* lists[]={cmd.Get()};
            queue->ExecuteCommandLists(1,lists); Check(queue->Signal(fence.Get(),++serial));
            Check(fence->SetEventOnCompletion(serial,event));
            Require(WaitForSingleObject(event,30000)==WAIT_OBJECT_0,"GPU timeout");
            Check(device->GetDeviceRemovedReason());
            Check(allocator->Reset()); Check(cmd->Reset(allocator.Get(),nullptr));
        };
        auto buffer=[&](UINT64 bytes,D3D12_HEAP_TYPE type,D3D12_RESOURCE_STATES state) {
            ComPtr<ID3D12Resource> r;
            auto heap=CD3DX12_HEAP_PROPERTIES(type); auto desc=CD3DX12_RESOURCE_DESC::Buffer(bytes);
            Check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,state,nullptr,IID_PPV_ARGS(&r)));
            return r;
        };
        // The blocker is not part of the visible G-buffer: it still casts a shadow.
        XMFLOAT3 vertices[]={{-0.75f,0,-0.75f},{0.75f,0,-0.75f},{-0.75f,0,0.75f},{0.75f,0,0.75f}};
        UINT indices[]={0,1,2,2,1,3};
        auto vb=buffer(sizeof(vertices),D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);
        auto ib=buffer(sizeof(indices),D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);
        void* mapped=nullptr;
        Check(vb->Map(0,nullptr,&mapped)); memcpy(mapped,vertices,sizeof(vertices)); vb->Unmap(0,nullptr);
        Check(ib->Map(0,nullptr,&mapped)); memcpy(mapped,indices,sizeof(indices)); ib->Unmap(0,nullptr);
        Require(rt.Initialize(device.Get(),cmd.Get(),128,64),"DXR initialization failed");
        Require(rt.BuildBLAS(cmd.Get(),vb.Get(),4,sizeof(XMFLOAT3),ib.Get(),6),"BLAS failed");
        auto heap=CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
        auto desc=CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32G32B32A32_FLOAT,128,64,1,1);
        ComPtr<ID3D12Resource> position,normal;
        Check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&position)));
        Check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&normal)));
        std::vector<XMFLOAT4> positions(128*64),normals(128*64,XMFLOAT4(0.5f,1,0.5f,1));
        for (int y=0;y<64;++y) for(int x=0;x<128;++x)
            positions[y*128+x]=XMFLOAT4((x+0.5f)/128*8-4,0,(y+0.5f)/64*4-2,1);
        auto uploadPos=buffer(GetRequiredIntermediateSize(position.Get(),0,1),D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);
        auto uploadN=buffer(GetRequiredIntermediateSize(normal.Get(),0,1),D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);
        D3D12_SUBRESOURCE_DATA data={positions.data(),128*sizeof(XMFLOAT4),128*64*sizeof(XMFLOAT4)};
        UpdateSubresources(cmd.Get(),position.Get(),uploadPos.Get(),0,0,1,&data);
        data.pData=normals.data(); UpdateSubresources(cmd.Get(),normal.Get(),uploadN.Get(),0,0,1,&data);
        D3D12_RESOURCE_BARRIER transitions[]={
            CD3DX12_RESOURCE_BARRIER::Transition(position.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE),
            CD3DX12_RESOURCE_BARRIER::Transition(normal.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE)};
        cmd->ResourceBarrier(2,transitions);
        ComPtr<ID3D12DescriptorHeap> descriptors;
        D3D12_DESCRIPTOR_HEAP_DESC hd={D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,4,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
        Check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&descriptors)));
        UINT increment=device->GetDescriptorHandleIncrementSize(hd.Type);
        auto cpu=descriptors->GetCPUDescriptorHandleForHeapStart();
        D3D12_SHADER_RESOURCE_VIEW_DESC srv={}; srv.Format=desc.Format;
        srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D; srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srv.Texture2D.MipLevels=1;
        cpu.ptr+=increment; device->CreateShaderResourceView(position.Get(),&srv,cpu);
        cpu.ptr+=increment; device->CreateShaderResourceView(normal.Get(),&srv,cpu);
        cpu.ptr+=increment;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav={};uav.Format=DXGI_FORMAT_R32G32_FLOAT;uav.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(rt.GetOutputTexture(),nullptr,&uav,cpu);
        rt.SetGBufferHeap(descriptors.Get());rt.SetOutputUavSlot(3);
        auto outputDesc=rt.GetOutputTexture()->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint={};UINT64 bytes=0;
        device->GetCopyableFootprints(&outputDesc,0,1,0,&footprint,nullptr,nullptr,&bytes);
        auto readback=buffer(bytes,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST);
        submit();
        auto trace=[&](float x,float height,float angle,RTShadowMode mode) {
            D3D12_RAYTRACING_INSTANCE_DESC instance={};
            XMFLOAT4X4 matrix;XMStoreFloat4x4(&matrix,XMMatrixTranspose(XMMatrixTranslation(x,height,0)));
            memcpy(instance.Transform,&matrix,sizeof(instance.Transform));
            instance.InstanceMask=0xff;instance.Flags=D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
            instance.AccelerationStructure=rt.GetBLASAddress(0);
            D3D12_RAYTRACING_INSTANCE_DESC receiver=instance;
            XMStoreFloat4x4(&matrix,XMMatrixTranspose(XMMatrixScaling(8,1,4)));
            memcpy(receiver.Transform,&matrix,sizeof(receiver.Transform));
            Require(rt.BuildTLAS(cmd.Get(),{instance,receiver}),"TLAS failed");
            rt.SetMode(mode);rt.UpdateParams({0,-1,0},{0,0,0},XMMatrixIdentity(),1,angle,mode,13);
            rt.DispatchRays(cmd.Get());
            D3D12_RESOURCE_BARRIER b=CD3DX12_RESOURCE_BARRIER::Transition(rt.GetOutputTexture(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_SOURCE);
            cmd->ResourceBarrier(1,&b);
            CD3DX12_TEXTURE_COPY_LOCATION dst(readback.Get(),footprint),src(rt.GetOutputTexture(),0);
            cmd->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
            std::swap(b.Transition.StateBefore,b.Transition.StateAfter);cmd->ResourceBarrier(1,&b);
            submit();
            std::vector<float> mask(128*64);
            Check(readback->Map(0,nullptr,&mapped));
            for(int y=0;y<64;++y)for(int x=0;x<128;++x)
                mask[y*128+x]=reinterpret_cast<float*>(static_cast<char*>(mapped)+y*footprint.Footprint.RowPitch)[x*2];
            readback->Unmap(0,nullptr);return mask;
        };
        auto hard=trace(0,2,0,RTShadowMode::Hard);
        Require(hard[32*128+64]==0 && hard[32*128+10]==1,"Hard mask does not distinguish shadow/light");
        auto zero=trace(0,2,0,RTShadowMode::Soft);
        Require(hard==zero,"Zero-size source differs from hard shadows");
        auto moved=trace(2,2,0,RTShadowMode::Hard);
        Require(moved[32*128+64]==1 && moved[32*128+96]==0,"Shadow did not follow instance translation");
        auto countPartial=[](const std::vector<float>& m){return std::count_if(m.begin(),m.end(),[](float v){return v>0 && v<1;});};
        auto smallMask=trace(0,2,1,RTShadowMode::Soft);
        auto large=trace(0,2,8,RTShadowMode::Soft);
        auto distant=trace(0,5,8,RTShadowMode::Soft);
        auto a=countPartial(smallMask),b=countPartial(large),c=countPartial(distant);
        std::printf("Penumbra pixels: 1deg=%lld, 8deg=%lld, 8deg distant=%lld\n",(long long)a,(long long)b,(long long)c);
        Require(b>a && c>b,"Penumbra does not grow with source size and blocker distance");

        // Run the real geometry -> DXR -> lighting path, not just an isolated ray dispatch.
        trace(0,2,8,RTShadowMode::Soft);
        renderer.CreateIBLResources(device.Get(),cmd.Get());
        Require(renderer.IsIBLReady(),"IBL assets missing for lighting integration test");
        D3D12_DESCRIPTOR_RANGE textures={D3D12_DESCRIPTOR_RANGE_TYPE_SRV,5,0,0,0};
        D3D12_ROOT_PARAMETER roots[2]={};
        roots[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_CBV;
        roots[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        roots[1].DescriptorTable={1,&textures};
        D3D12_STATIC_SAMPLER_DESC sampler={};sampler.Filter=D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU=sampler.AddressV=sampler.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxLOD=D3D12_FLOAT32_MAX;
        D3D12_ROOT_SIGNATURE_DESC rootDesc={2,roots,1,&sampler,D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
        ComPtr<ID3DBlob> signature,error,vs,ps;
        Check(D3D12SerializeRootSignature(&rootDesc,D3D_ROOT_SIGNATURE_VERSION_1,&signature,&error));
        ComPtr<ID3D12RootSignature> geometryRoot;
        Check(device->CreateRootSignature(0,signature->GetBufferPointer(),signature->GetBufferSize(),IID_PPV_ARGS(&geometryRoot)));
        Check(D3DCompile(Shaders::GeometryVS,strlen(Shaders::GeometryVS),nullptr,nullptr,nullptr,"main","vs_5_0",0,0,&vs,&error));
        Check(D3DCompile(Shaders::GeometryPS,strlen(Shaders::GeometryPS),nullptr,nullptr,nullptr,"main","ps_5_0",0,0,&ps,&error));
        D3D12_INPUT_ELEMENT_DESC layout[]={
            {"POSITION",0,DXGI_FORMAT_R32G32B32_FLOAT,0,0,D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,0},
            {"NORMAL",0,DXGI_FORMAT_R32G32B32_FLOAT,0,12,D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,0},
            {"TEXCOORD",0,DXGI_FORMAT_R32G32_FLOAT,0,24,D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,0}};
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline={};
        pipeline.pRootSignature=geometryRoot.Get();pipeline.VS={vs->GetBufferPointer(),vs->GetBufferSize()};
        pipeline.PS={ps->GetBufferPointer(),ps->GetBufferSize()};pipeline.InputLayout={layout,3};
        pipeline.RasterizerState=CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);pipeline.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
        pipeline.BlendState=CD3DX12_BLEND_DESC(D3D12_DEFAULT);pipeline.DepthStencilState=CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
        pipeline.SampleMask=UINT_MAX;pipeline.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pipeline.NumRenderTargets=5;pipeline.SampleDesc.Count=1;pipeline.DSVFormat=DXGI_FORMAT_D32_FLOAT;
        DXGI_FORMAT formats[]={DXGI_FORMAT_R8G8B8A8_UNORM,DXGI_FORMAT_R32G32B32A32_FLOAT,DXGI_FORMAT_R16G16B16A16_FLOAT,DXGI_FORMAT_R8G8B8A8_UNORM,DXGI_FORMAT_R16G16_FLOAT};
        std::copy(formats,formats+5,pipeline.RTVFormats);
        ComPtr<ID3D12PipelineState> geometryPSO;
        Check(device->CreateGraphicsPipelineState(&pipeline,IID_PPV_ARGS(&geometryPSO)));
        Vertex ground[]={{{-4,0,-2},{0,1,0},{0,0}},{{4,0,-2},{0,1,0},{1,0}},{{-4,0,2},{0,1,0},{0,1}},{{4,0,2},{0,1,0},{1,1}}};
        auto groundVB=buffer(sizeof(ground),D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);
        Check(groundVB->Map(0,nullptr,&mapped));memcpy(mapped,ground,sizeof(ground));groundVB->Unmap(0,nullptr);
        auto cb=buffer(sizeof(SceneConstantBuffer),D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);
        SceneConstantBuffer constants={};
        XMMATRIX viewProjection=XMMatrixLookAtLH(XMVectorSet(0,8,0,1),XMVectorZero(),XMVectorSet(0,0,1,0))*XMMatrixOrthographicLH(8,4,0.1f,20);
        XMStoreFloat4x4(&constants.worldViewProj,XMMatrixTranspose(viewProjection));
        constants.prevWorldViewProj=constants.worldViewProj;
        XMStoreFloat4x4(&constants.world,XMMatrixIdentity());constants.textureScale={1,1};
        constants.materialFactor={0.8f,0,1,0};constants.invResolution={1.f/128,1.f/64};
        Check(cb->Map(0,nullptr,&mapped));memcpy(mapped,&constants,sizeof(constants));cb->Unmap(0,nullptr);
        // Albedo is a white texture; scalar PBR factors are supplied through the CB.
        ComPtr<ID3D12Resource> white;
        auto whiteDesc=CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R8G8B8A8_UNORM,1,1,1,1);
        Check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&whiteDesc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&white)));
        auto whiteUpload=buffer(GetRequiredIntermediateSize(white.Get(),0,1),D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);
        UINT whitePixel=0xffffffff;D3D12_SUBRESOURCE_DATA whiteData={&whitePixel,4,4};
        UpdateSubresources(cmd.Get(),white.Get(),whiteUpload.Get(),0,0,1,&whiteData);
        D3D12_RESOURCE_BARRIER whiteBarrier=CD3DX12_RESOURCE_BARRIER::Transition(white.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cmd->ResourceBarrier(1,&whiteBarrier);
        ComPtr<ID3D12DescriptorHeap> materialHeap,dsvHeap;
        hd.NumDescriptors=5;Check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&materialHeap)));
        srv.Format=whiteDesc.Format;cpu=materialHeap->GetCPUDescriptorHandleForHeapStart();
        for(int i=0;i<5;++i){device->CreateShaderResourceView(white.Get(),&srv,cpu);cpu.ptr+=increment;}
        hd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_DSV;hd.NumDescriptors=1;hd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        Check(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(&dsvHeap)));
        ComPtr<ID3D12Resource> depth;
        auto depthDesc=CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_D32_FLOAT,128,64,1,1,1,0,D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
        Check(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&depthDesc,D3D12_RESOURCE_STATE_DEPTH_WRITE,nullptr,IID_PPV_ARGS(&depth)));
        device->CreateDepthStencilView(depth.Get(),nullptr,dsvHeap->GetCPUDescriptorHandleForHeapStart());
        AtmosphereParams atmosphere;atmosphere.skyEnabled=false;atmosphere.fogEnabled=false;atmosphere.sunDirection={0,-1,0};
        Material material;material.textureIndex=0;
        UINT first=0,count=6;
        RenderingSystem::RenderData rd={};rd.vertexBuffer=groundVB.Get();rd.indexBuffer=ib.Get();rd.indexCount=6;
        rd.cbvAddress=cb->GetGPUVirtualAddress();rd.modelSrvHeap=materialHeap.Get();rd.srvDescriptorSize=increment;
        rd.materials=&material;rd.numMaterials=1;rd.materialStartIndex=&first;rd.materialIndexCount=&count;
        rd.cameraPos={0,8,0};XMStoreFloat4x4(&rd.viewProj,viewProjection);
        rt.SetGBufferHeap(renderer.GetGbufferSrvHeap());rt.SetOutputUavSlot(renderer.GetRtShadowUavSlot());
        renderer.EnsureRtShadowUav(device.Get(),rt.GetOutputTexture());renderer.EnsureRtShadowSrv(device.Get(),rt.GetOutputTexture());
        auto lightingDesc=renderer.GetLightingColorResource()->GetDesc();
        device->GetCopyableFootprints(&lightingDesc,0,1,0,&footprint,nullptr,nullptr,&bytes);
        auto lightingReadback=buffer(bytes,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST);
        auto render=[&](RTShadowMode mode) {
            renderer.SetAtmosphereParams(atmosphere,viewProjection,rd.cameraPos);
            renderer.SetGlobalIntensity(1.0f);
            renderer.Update(0.0f);
            rt.SetMode(mode);rt.UpdateParams({0,-1,0},rd.cameraPos,XMMatrixIdentity(),1,8,mode,13);
            renderer.Render(cmd.Get(),depth.Get(),dsvHeap->GetCPUDescriptorHandleForHeapStart(),{},geometryRoot.Get(),geometryPSO.Get(),&rd,1,
                mode==RTShadowMode::Off ? D3D12_GPU_DESCRIPTOR_HANDLE{} : renderer.GetRtShadowSrvGpuHandle(),(UINT)mode,mode==RTShadowMode::Off ? nullptr : &rt);
            auto* color=renderer.GetLightingColorResource();
            D3D12_RESOURCE_BARRIER barrier=CD3DX12_RESOURCE_BARRIER::Transition(color,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_SOURCE);
            cmd->ResourceBarrier(1,&barrier);
            CD3DX12_TEXTURE_COPY_LOCATION dst(lightingReadback.Get(),footprint),src(color,0);
            cmd->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
            std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);cmd->ResourceBarrier(1,&barrier);submit();
            std::vector<float> red(128*64);Check(lightingReadback->Map(0,nullptr,&mapped));
            for(int y=0;y<64;++y)for(int x=0;x<128;++x) red[y*128+x]=PackedVector::XMConvertHalfToFloat(reinterpret_cast<uint16_t*>(static_cast<char*>(mapped)+y*footprint.Footprint.RowPitch)[x*4]);
            lightingReadback->Unmap(0,nullptr);return red;
        };
        auto unshadowed=render(RTShadowMode::Off),litHard=render(RTShadowMode::Hard),litSoft=render(RTShadowMode::Soft);
        std::printf("Lighting center: off=%.4f hard=%.4f soft=%.4f\n",unshadowed[32*128+64],litHard[32*128+64],litSoft[32*128+64]);
        Require(unshadowed[32*128+64]>litHard[32*128+64]+0.1f,"RT visibility not applied to direct lighting");
        Require(litHard[32*128+64]>0,"Ambient illumination was removed in shadow");
        Require(std::abs(unshadowed[32*128+10]-litHard[32*128+10])<0.001f,"Shadow changed illumination outside the occluded region");
        Require(std::all_of(litSoft.begin(),litSoft.end(),[](float v){return std::isfinite(v);}),"Non-finite denoised lighting");
        int softEdgePixels = 0;
        for (size_t i=0;i<litSoft.size();++i)
            if (litSoft[i]>litHard[i]+0.01f && litSoft[i]<unshadowed[i]-0.01f) ++softEdgePixels;
        std::printf("Soft penumbra in final lighting: %d pixels\n",softEdgePixels);
        Require(softEdgePixels>10,"Soft penumbra missing from final lighting");
        if (info) for(UINT64 i=0;i<info->GetNumStoredMessages();++i) {
            SIZE_T size=0;info->GetMessage(i,nullptr,&size);std::vector<char> message(size);
            auto* m=reinterpret_cast<D3D12_MESSAGE*>(message.data());info->GetMessage(i,m,&size);
            if(m->Severity<=D3D12_MESSAGE_SEVERITY_ERROR) {std::puts(m->pDescription);throw std::runtime_error("D3D12 validation error");}
        }
        CloseHandle(event);
        std::puts("PASS: lighting shaders, hard/soft visibility, offscreen blocker, transform update, zero radius, contact hardening, D3D12 validation");
        return 0;
    } catch(const std::exception& e) {std::fprintf(stderr,"FAIL: %s\n",e.what());return 1;}
}
