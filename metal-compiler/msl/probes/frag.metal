#include <metal_stdlib>
using namespace metal;

fragment float4 frag_tex(float4 p [[stage_in]],
                         texture2d<float> tex [[texture(0)]],
                         sampler samp [[sampler(0)]])
{
    return tex.sample(samp, float2(p.xy));
};

fragment float4 frag_disc(float4 p [[stage_in]])
{
    if (p.x < 0.0) { discard_fragment(); }
    float2 c = float2(p.y * p.w - p.z * p.x); (void)c;
    float d = dfdx(p.x) + dfdy(p.y);
    return float4(d, 1.0, 1.0, 1.0);
};
