Texture2D image : register(t0);
SamplerState sampling : register(s0);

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

float4 psY(Vertex v) : SV_Target {
    float3 rgb = image.Sample(sampling, v.uv).rgb;
    return float4(dot(rgb, float3(.256788, .504129, .097906)) + 16.0 / 255, 0, 0, 1);
}

float4 psUV(Vertex v) : SV_Target {
    float3 rgb = image.Sample(sampling, v.uv).rgb;
    return float4(
        dot(rgb, float3(-.148223, -.290993, .439216)) + 128.0 / 255,
        dot(rgb, float3(.439216, -.367788, -.071427)) + 128.0 / 255,
        0, 1);
}
