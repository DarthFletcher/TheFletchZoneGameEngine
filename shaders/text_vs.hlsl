cbuffer TextTransform : register(b0)
{
    float4x4 gWorldViewProjection;
};

struct VSInput
{
    float3 position : POSITION;
    float2 uv       : TEXCOORD0;
    float4 color    : COLOR0;
    uint renderMode : TEXCOORD1;
};

struct VSOutput
{
    float4 position : SV_POSITION;
    float2 uv       : TEXCOORD0;
    float4 color    : COLOR0;
    nointerpolation uint renderMode : TEXCOORD1;
};

VSOutput main(VSInput input)
{
    VSOutput output;
    output.position = mul(float4(input.position, 1.0f), gWorldViewProjection);
    output.uv = input.uv;
    output.color = input.color;
    output.renderMode = input.renderMode;
    return output;
}
