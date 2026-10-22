#include <metal_stdlib>
using namespace metal;

kernel void k(device float *buf [[buffer(0)]],
              texture2d<float, access::write> out [[texture(1)]],
              device atomic_uint *ctr [[buffer(2)]],
              threadgroup float *tg [[threadgroup(0)]],
              uint2 gt [[thread_position_in_grid]],
              uint2 lt [[thread_position_in_threadgroup]],
              uint2 sg [[threadgroup_position_in_grid]],
              uint2 tsz [[threads_per_threadgroup]])
{
    uint i = lt.x;
    tg[i] = buf[gt.x];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    float acc = tg[tsz.x - 1 - i];
    atomic_fetch_add_explicit(ctr, 1u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_device);
    out.write(float4(sin(acc) + cos(acc), acc / 3.0, 0.0, 1.0), uint2(gt.x, gt.y));
}
