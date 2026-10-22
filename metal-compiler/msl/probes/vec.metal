// vec: float4 device-buffer ops — vector load/mul/add/store mapping probe.
kernel void vec4_kernel(device float4 *in [[buffer(0)]],
                        device float4 *out [[buffer(1)]],
                        uint gid [[thread_position_in_grid]])
{
    float4 v = in[gid];
    v = v * 2.0 + 1.0;
    out[gid] = v;
}
