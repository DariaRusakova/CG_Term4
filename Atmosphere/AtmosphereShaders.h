#pragma once

namespace AtmosphereShaders {

    static const char* HLSL = R"(
    cbuffer AtmosphereCB : register(b1) {
        row_major float4x4 atm_invViewProj;
        float4x4 atm_viewProj;
        float4   atm_sunDir;        
        float4   atm_sunColor;     
        float4   atm_betaR;        
        float4   atm_betaM;        
        float4   atm_misc;       
        float4   atm_cameraPos;
        float4   atm_resolution;
        float4   atm_fogParams;
    };

    static const float ATM_PI = 3.14159265;

    float Atm_PhaseR(float cosTheta) {
        return 3.0 / (16.0 * ATM_PI) * (1.0 + cosTheta * cosTheta);
    }

    float Atm_PhaseM(float cosTheta, float g) {
        float g2 = g * g;
        float denom = pow(max(1.0 + g2 - 2.0 * g * cosTheta, 1e-4), 1.5);
        return (1.0 - g2) / (4.0 * ATM_PI * denom);
    }

    // Hoffman-Preetham
    float Atm_OptDepth(float h01, float scaleHeight01) {
        return exp(-h01 / max(scaleHeight01, 1e-5)) * scaleHeight01;
    }

    // Rayleigh + Mie
    float3 Atm_IntegrateOD(float camHeight01, float rayUpY, float dist,
                           float3 betaR, float3 betaM,
                           float HR01, float HM01) {
        float atmH = atm_misc.x;
        float midH = saturate(camHeight01 + rayUpY * dist / (2.0 * atmH));

        float3 odR = betaR * (Atm_OptDepth(midH, HR01) * atmH) * (dist / atmH);
        float3 odM = betaM * (Atm_OptDepth(midH, HM01) * atmH) * (dist / atmH);
        return odR + odM;
    }


    float3 AtmosphereColor(float3 viewDir, float3 camPos, float dist,
                           float3 sunDir,
                           float3 betaR, float3 betaM, float g,
                           out float3 transmittance)
    {
        float atmH  = atm_misc.x;
        float camH01 = saturate(camPos.y / atmH);
        float HR01 = 0.25;   // 15 km / 60 km — масштаб Рэлея
        float HM01 = 0.02;   // 1.2 km / 60 km — масштаб Ми

        float sampleDist = min(dist, 60000.0);

        float cosTheta = dot(viewDir, sunDir);

        float3 odView = Atm_IntegrateOD(camH01, viewDir.y, sampleDist,
                                        betaR, betaM, HR01, HM01);

        float midH01 = saturate(camH01 + viewDir.y * sampleDist / (2.0 * atmH));
        float3 odSun = Atm_IntegrateOD(midH01, sunDir.y, 60000.0,
                                       betaR, betaM, HR01, HM01);

        float3 T_view = exp(-odView);
        float3 T_sun  = exp(-odSun);

        float phaseR = Atm_PhaseR(cosTheta);
        float phaseM = Atm_PhaseM(cosTheta, g);

        float3 inscatter = betaR * phaseR + betaM * phaseM;
        float3 L = atm_sunColor.rgb * atm_sunDir.w;  // intensity
        float3 color = L * inscatter * T_sun * (1.0 - T_view);

        transmittance = T_view;
        return color;
    }

    float3 AtmosphereColorFog(float3 viewDir, float3 camPos, float dist,
                              float3 sunDir,
                              float3 betaR, float3 betaM, float g,
                              out float3 transmittance)
    {
        float atmH  = atm_misc.x;
        float camH01 = saturate(camPos.y / atmH);
        float HR01 = 0.25;
        float HM01 = 0.02;

        float sampleDist = min(dist, 60000.0);

        float cosTheta = dot(viewDir, sunDir);

        float3 odView = Atm_IntegrateOD(camH01, viewDir.y, sampleDist,
                                        betaR, betaM, HR01, HM01)
                        * max(atm_fogParams.x, 1.0);   // <- множитель тумана

        float midH01 = saturate(camH01 + viewDir.y * sampleDist / (2.0 * atmH));
        float3 odSun = Atm_IntegrateOD(midH01, sunDir.y, 60000.0,
                                       betaR, betaM, HR01, HM01);

        float3 T_view = exp(-odView);
        float3 T_sun  = exp(-odSun);

        float phaseR = Atm_PhaseR(cosTheta);
        float phaseM = Atm_PhaseM(cosTheta, g);

        float3 inscatter = betaR * phaseR + betaM * phaseM;
        float3 L = atm_sunColor.rgb * atm_sunDir.w;
        float3 color = L * inscatter * T_sun * (1.0 - T_view);

        transmittance = T_view;
        return color;
    }

    float3 Atm_Apply(float3 worldPosLinear, float3 color)
    {
        if (atm_misc.z < 0.5) return color;

        float3 sunDirWorld = normalize(atm_sunDir.xyz);
        float3 betaR = atm_betaR.xyz * atm_sunColor.w;  // rayleighScale
        float3 betaM = atm_betaM.xyz * atm_betaR.w;     // mieScale
        float  g     = atm_betaM.w;
        float3 camPos = atm_cameraPos.xyz;

        bool isSky = (dot(worldPosLinear, worldPosLinear) < 1e-4);

        if (isSky) {
            float2 ndc = (worldPosLinear.xy * 0.0);
            return color;
        }
        return color;
    }
)";

    static const char* HLSL_MainHook = R"(
    if (atm_misc.z > 0.5) {
        float3 sunDirWorld = normalize(atm_sunDir.xyz);
        float3 betaR = atm_betaR.xyz * atm_sunColor.w;
        float3 betaM = atm_betaM.xyz * atm_betaR.w;
        float  g     = atm_betaM.w;
        float3 camPos = atm_cameraPos.xyz;

        bool isSky = (dot(worldPos.xyz, worldPos.xyz) < 1e-4);

        float3 transmittance = float3(1.0, 1.0, 1.0);
        if (isSky) {
            float2 ndc = position.xy / atm_resolution.xy * 2.0 - 1.0;
            ndc.y = -ndc.y;
            float4 worldFar = mul(float4(ndc, 1.0, 1.0), atm_invViewProj);
            float3 worldFarPos = worldFar.xyz / worldFar.w;
            float3 viewDir = normalize(worldFarPos - camPos);
            float3 skyColor = AtmosphereColor(viewDir, camPos, 1e6, sunDirWorld,
                                              betaR, betaM, g, transmittance);
            color = skyColor;
        }
        else if (atm_misc.w > 0.5) {
            float3 viewDir = normalize(worldPos.xyz - camPos);
            float dist = length(worldPos.xyz - camPos);
            float3 atmColor = AtmosphereColor(viewDir, camPos, dist, sunDirWorld,
                                              betaR, betaM, g, transmittance);
            color = color * transmittance + atmColor;
        }
    }
)";

} 