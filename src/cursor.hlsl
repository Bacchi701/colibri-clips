// Dibuja el puntero del ratón sobre la imagen capturada.
// Ya compilado en cursor_shader.h (vs_4_0 y ps_4_0, con d3dcompiler_47).
void vs(float4 v : V, out float4 pos : SV_Position, out float2 uv : TEXCOORD0)
{
    pos = float4(v.xy, 0, 1);
    uv = v.zw;
}

Texture2D tex : register(t0);
SamplerState smp : register(s0);

float4 ps(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    return tex.Sample(smp, uv);
}
