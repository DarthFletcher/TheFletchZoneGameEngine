Texture2D<float2> gFontAtlas : register(t0);

cbuffer TextStyle : register(b1)
{
    float4 gTextColor;
    float gOpacity;
    float gRenderMode;
    float gSdfDistanceRange;
    float2 gTextPadding;
};

SamplerState gLinearSampler : register(s0);

struct PSInput
{
    float4 position : SV_POSITION;
    float2 uv       : TEXCOORD0;
    float4 color    : COLOR0;
    nointerpolation uint renderMode : TEXCOORD1;
};

float4 main(PSInput input) : SV_TARGET
{
    const float2 atlasSample = gFontAtlas.Sample(gLinearSampler, input.uv);
    const float rasterCoverage = atlasSample.r;
    const float sdfCoverage = atlasSample.g;
    const float sdfAntialiasWidth = max(fwidth(sdfCoverage) * (8.0f / max(gSdfDistanceRange, 0.001f)) * 0.75f, 0.003f);
    const float sdfAlpha = smoothstep(0.5f - sdfAntialiasWidth, 0.5f + sdfAntialiasWidth, sdfCoverage);
    // Mode 0 inherits the current global setting; 1 and 2 select Raster and SDF per label inside the shared batch.
    const float globalCoverage = gRenderMode < 0.5f ? rasterCoverage : sdfAlpha;
    const float coverage = input.renderMode == 1 ? rasterCoverage :
        input.renderMode == 2 ? sdfAlpha : globalCoverage;
    const float alpha = saturate(coverage * gTextColor.a * input.color.a * gOpacity);
    return float4(gTextColor.rgb * input.color.rgb, alpha);
}
