; ModuleID = 'air/tri.air'
source_filename = "msl/tri.metal"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx27.0.0"

; Function Attrs: mustprogress nofree norecurse nosync nounwind willreturn memory(none)
define <{ <4 x float>, <2 x float> }> @vs_main(i32 noundef %0, ptr addrspace(2) noundef readonly captures(none) "air-buffer-no-alias" %1, ptr addrspace(2) noundef readonly captures(none) "air-buffer-no-alias" %2) local_unnamed_addr #0 {
  %4 = zext i32 %0 to i64
  %5 = getelementptr inbounds <3 x float>, ptr addrspace(2) %1, i64 %4
  %6 = load <3 x float>, ptr addrspace(2) %5, align 16, !tbaa !34, !alias.scope !37, !noalias !40
  %7 = shufflevector <3 x float> %6, <3 x float> poison, <4 x i32> <i32 0, i32 1, i32 2, i32 poison>
  %8 = insertelement <4 x float> %7, float 1.000000e+00, i64 3
  %9 = getelementptr inbounds <2 x float>, ptr addrspace(2) %2, i64 %4
  %10 = load <2 x float>, ptr addrspace(2) %9, align 8, !tbaa !34, !alias.scope !40, !noalias !37
  %11 = insertvalue <{ <4 x float>, <2 x float> }> undef, <4 x float> %8, 0
  %12 = insertvalue <{ <4 x float>, <2 x float> }> %11, <2 x float> %10, 1
  ret <{ <4 x float>, <2 x float> }> %12
}

; Function Attrs: mustprogress nofree norecurse nosync nounwind willreturn memory(none)
define <4 x float> @fs_main(<4 x float> noundef %0) local_unnamed_addr #1 {
  ret <4 x float> <float 2.000000e-01, float 5.000000e-01, float f0x3F666666, float 1.000000e+00>
}

; Function Attrs: mustprogress nofree norecurse nosync nounwind willreturn memory(argmem: readwrite)
define void @ck_main(ptr addrspace(1) noundef captures(none) "air-buffer-no-alias" %0, i32 noundef %1) local_unnamed_addr #2 {
  %3 = zext i32 %1 to i64
  %4 = getelementptr inbounds float, ptr addrspace(1) %0, i64 %3
  %5 = load float, ptr addrspace(1) %4, align 4, !tbaa !42, !alias.scope !44
  %6 = fmul fast float %5, 2.000000e+00
  %7 = fadd fast float %6, 1.000000e+00
  store float %7, ptr addrspace(1) %4, align 4, !tbaa !42, !alias.scope !44
  ret void
}

attributes #0 = { mustprogress nofree norecurse nosync nounwind willreturn memory(none) "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="0" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }
attributes #1 = { mustprogress nofree norecurse nosync nounwind willreturn memory(none) "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="128" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }
attributes #2 = { mustprogress nofree norecurse nosync nounwind willreturn memory(argmem: readwrite) "approx-func-fp-math"="true" "frame-pointer"="all" "min-legal-vector-width"="0" "no-builtins" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "stack-protector-buffer-size"="8" "unsafe-fp-math"="true" }

!llvm.module.flags = !{!0, !1, !2, !3, !4, !5, !6, !7, !8}
!air.vertex = !{!9}
!air.fragment = !{!17}
!air.kernel = !{!22}
!air.compile_options = !{!27, !28, !29}
!llvm.ident = !{!30}
!air.version = !{!31}
!air.language_version = !{!32}
!air.source_file_name = !{!33}

!0 = !{i32 2, !"SDK Version", [2 x i32] [i32 27, i32 0]}
!1 = !{i32 1, !"wchar_size", i32 4}
!2 = !{i32 7, !"frame-pointer", i32 2}
!3 = !{i32 7, !"air.max_device_buffers", i32 31}
!4 = !{i32 7, !"air.max_constant_buffers", i32 31}
!5 = !{i32 7, !"air.max_threadgroup_buffers", i32 31}
!6 = !{i32 7, !"air.max_textures", i32 128}
!7 = !{i32 7, !"air.max_read_write_textures", i32 8}
!8 = !{i32 7, !"air.max_samplers", i32 16}
!9 = !{ptr @vs_main, !10, !13}
!10 = !{!11, !12}
!11 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!12 = !{!"air.vertex_output", !"generated(2uvDv2_f)", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!13 = !{!14, !15, !16}
!14 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!15 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float3", !"air.arg_name", !"verts"}
!16 = !{i32 2, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"float2", !"air.arg_name", !"uvs"}
!17 = !{ptr @fs_main, !18, !20}
!18 = !{!19}
!19 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!20 = !{!21}
!21 = !{i32 0, !"air.fragment_input", !"generated(3posDv4_f)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos", !"air.arg_unused"}
!22 = !{ptr @ck_main, !23, !24}
!23 = !{}
!24 = !{!25, !26}
!25 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!26 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
!27 = !{!"air.compile.denorms_disable"}
!28 = !{!"air.compile.fast_math_enable"}
!29 = !{!"air.compile.framebuffer_fetch_enable"}
!30 = !{!"Apple metal version 32023.883 (metalfe-32023.883)"}
!31 = !{i32 2, i32 8, i32 0}
!32 = !{!"Metal", i32 4, i32 0, i32 0}
!33 = !{!"/Users/prabhat/Downloads/ios-rosemary/upstream-sweet/metal-compiler/msl/tri.metal"}
!34 = !{!35, !35, i64 0}
!35 = !{!"omnipotent char", !36, i64 0}
!36 = !{!"Simple C++ TBAA"}
!37 = !{!38}
!38 = distinct !{!38, !39, !"air-alias-scope-arg(1)"}
!39 = distinct !{!39, !"air-alias-scopes(vs_main)"}
!40 = !{!41}
!41 = distinct !{!41, !39, !"air-alias-scope-arg(2)"}
!42 = !{!43, !43, i64 0}
!43 = !{!"float", !35, i64 0}
!44 = !{!45}
!45 = distinct !{!45, !46, !"air-alias-scope-arg(0)"}
!46 = distinct !{!46, !"air-alias-scopes(ck_main)"}
