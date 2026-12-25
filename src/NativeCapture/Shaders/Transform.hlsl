Texture2D desktop : register(t0);
Texture2D pointerImage : register(t1);
SamplerState linearSample : register(s0);

cbuffer Params : register(b0) {
    float2 outputSize;
    float2 logicalSize;
    float2 pointerPosition;
    float2 pointerSize;
    uint rotation;
    uint mode;
    uint show;
    uint pad;
};

struct Vertex {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

Vertex vs(uint id : SV_VertexID) {
    Vertex v;
    v.uv = float2((id << 1) & 2, id & 2);
    v.position = float4(v.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return v;
}

float4 ps(Vertex v) : SV_Target {
    float2 uv = v.uv;
    float2 source = uv;
    if (rotation == 2) source = float2(uv.y, 1 - uv.x);
    if (rotation == 3) source = 1 - uv;
    if (rotation == 4) source = float2(1 - uv.y, uv.x);
    float4 color = desktop.Sample(linearSample, source);
    float2 p = floor(uv * logicalSize) - pointerPosition;
    if (show && all(p >= 0) && all(p < pointerSize)) {
        float4 mouse = pointerImage.Load(int3(p, 0));
        if (mode == 1) color.rgb = mouse.rgb * mouse.a + color.rgb * (1 - mouse.a);
        if (mode == 2) color.rgb = mouse.a > .5 ? float3((uint3(round(color.rgb * 255)) ^ uint3(round(mouse.rgb * 255)))) / 255 : mouse.rgb;
        if (mode == 3) {
            uint3 background = uint3(round(color.rgb * 255));
            uint mask = mouse.a > .5 ? 255 : 0;
            color.rgb = float3((background & mask) ^ uint3(round(mouse.rgb * 255))) / 255;
        }
    }
    return float4(color.rgb, 1);
}
