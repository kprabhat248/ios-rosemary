// tri: minimal vertex + fragment, no resources (first AIR pipeline sanity test)
struct VSOut { float4 pos [[position]]; float2 uv; };

vertex VSOut vs_main(uint vid [[vertex_id]],
                     constant float3 *verts,
                     constant float2 *uvs)
{
    VSOut o;
    o.pos = float4(verts[vid], 1.0);
    o.uv  = uvs[vid];
    return o;
};

fragment float4 fs_main(float4 pos [[stage_in]])
{
    return float4(0.2, 0.5, 0.9, 1.0);
};

kernel void ck_main(device float *out, uint gid [[thread_position_in_grid]])
{
    out[gid] = out[gid] * 2.0 + 1.0;
};
