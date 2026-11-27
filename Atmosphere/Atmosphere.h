#pragma once
#include <DirectXMath.h>
#include <d3d12.h>

struct AtmosphereParams {
    DirectX::XMFLOAT3 sunDirection = { 0.6f, -0.25f, 0.4f };
    float             sunIntensity = 200000.0f;
    DirectX::XMFLOAT3 sunColor = { 1.0f, 0.96f, 0.9f };

    float rayleighScale = 1.0f;
    float mieScale = 1.0f;
    float mieG = 0.76f;
    float atmosphereHeight = 60000.0f;
    float planetRadius = 6371000.0f;
    float fogDensity = 1.0f;

    bool skyEnabled = true;
    bool fogEnabled = true;
};


struct alignas(256) AtmosphereCB {
    DirectX::XMFLOAT4X4 invViewProj;    
    DirectX::XMFLOAT4X4 viewProj;      
    DirectX::XMFLOAT4   sunDir;       
    DirectX::XMFLOAT4   sunColor;      
    DirectX::XMFLOAT4   betaRayleigh;  
    DirectX::XMFLOAT4   betaMie;        
    DirectX::XMFLOAT4   misc;          
    DirectX::XMFLOAT4   cameraPos;     
    DirectX::XMFLOAT4   resolution; 
    DirectX::XMFLOAT4   fogParams;
};
static_assert(sizeof(AtmosphereCB) == 256, "AtmosphereCB must be 256 bytes");

namespace AtmosphereDefaults {
    static const DirectX::XMFLOAT3 kBetaRayleigh = { 5.8e-6f, 13.5e-6f, 33.1e-6f };
    static const DirectX::XMFLOAT3 kBetaMie = { 21.0e-6f, 21.0e-6f, 21.0e-6f };
}