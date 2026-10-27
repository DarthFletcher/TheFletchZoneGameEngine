Texture2D<float> gFontAtlas : register(t0);

cbuffer TextStyle : register(b1)
{
    float4 gTextColor;
    float gOpacity;
    float3 gTextPadding;
};

SamplerState gLinearSampler : register(s0);

struct PSInput
{
    float4 position : SV_POSITION;
    float2 uv       : TEXCOORD0;
    float4 color    : COLOR0;
};

float4 main(PSInput input) : SV_TARGET
{
    const float coverage = gFontAtlas.Sample(gLinearSampler, input.uv);
    const float alpha = saturate(coverage * gTextColor.a * input.color.a * gOpacity);
    return float4(gTextColor.rgb * input.color.rgb, alpha);
}
