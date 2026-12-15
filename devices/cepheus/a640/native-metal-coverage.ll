; SPDX-License-Identifier: MIT
; Based on the MIT AIR interfaces in components/metal/plugin/tools/kernels/
; tri_fb_fs.ll and tri_mrt1_fs.ll. The RG32Float mask is attachment 1.
; Two overlapping quads in one draw must accumulate both contributions.
;
; fragment float2 coverage_fs(float2 c [[color(1)]]) [[color(1)]]
; {
;     return c + float2(0.125, 0.25);
; }

source_filename = "coverage_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <2 x float> @coverage_fs(<2 x float> %c) local_unnamed_addr {
  %sum = fadd <2 x float> %c, <float 1.250000e-01, float 2.500000e-01>
  ret <2 x float> %sum
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @coverage_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 1, i32 0, !"air.arg_type_name", !"float2"}
!5 = !{!6}
!6 = !{i32 0, !"air.render_target", i32 1, !"air.arg_type_name", !"float2", !"air.arg_name", !"c"}
