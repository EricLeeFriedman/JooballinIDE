// ui.hlsl - the shader pair that draws every quad of a draw list (draw.h).
//
// Each instance is one quad: a pixel rectangle, an atlas texel rectangle and
// a color. The vertex shader expands it into a four vertex strip; the pixel
// shader reads the atlas texel unfiltered, shapes glyph coverage with the
// text gamma and outputs straight alpha. render_cpu.cpp implements the same
// rules in software and must be kept in sync.

cbuffer Frame : register(b0) {
    float4 viewport;   // xy: 2 / target size in pixels
    float4 text;       // x: coverage exponent for dark text, y: for light text
};

struct Instance {
    float4 rect   : RECT;
    float4 uv     : UV;
    float4 color  : COLOR;
    uint   corner : SV_VertexID;   // 0..3: the corners of the quad as a strip
};

struct Fragment {
    float4 position : SV_Position;
    float2 uv       : TEXCOORD0;
    float4 color    : COLOR;
};

Fragment vs_main(Instance input) {
    float2 corner = float2((float)(input.corner & 1), (float)(input.corner >> 1));
    float2 p = lerp(input.rect.xy, input.rect.zw, corner);
    Fragment output;
    output.position = float4(p.x * viewport.x - 1.0, 1.0 - p.y * viewport.y, 0.0, 1.0);
    output.uv = lerp(input.uv.xy, input.uv.zw, corner);
    output.color = input.color;
    return output;
}

Texture2D<float> atlas : register(t0);

float4 ps_main(Fragment input) : SV_Target {
    float coverage = saturate(atlas.Load(int3((int2)floor(input.uv), 0)));
    float luminance = dot(input.color.rgb, float3(0.2126, 0.7152, 0.0722));
    // abs() tells the compiler the base of pow is never negative.
    float alpha = input.color.a * pow(abs(coverage), lerp(text.x, text.y, luminance));
    return float4(input.color.rgb, alpha);
}
