#include <metal_stdlib>
using namespace metal;

texture2d<float> tex;
sampler samp;

fragment float4 frag_tex(float4 p [[stage_in]]) {
    return tex.sample(samp, float2(p.xy));
};
