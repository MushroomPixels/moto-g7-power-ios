; M11 test kernels for OceanMetal's compute path (docs/metal-m11.md), written by
; hand as AIR (Apple's Metal IR: LLVM IR with !air.* metadata), in the form Metal's
; compiler emits and tools/metalsh/air2ir3 reads. mk-m11.py assembles this into
; build/oceanmetal/m11/m11.metallib; mkcache-m11.sh compiles it into the shader cache.
; The equivalent Metal source of each kernel is in the comment above it.
; SPDX-License-Identifier: MIT

source_filename = "m11-kernels"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.7.0"

; kernel void m11_pattern(device uint *out [[buffer(0)]], constant uint &k [[buffer(1)]],
;                         device uint *ids [[buffer(2)]],
;                         uint gid [[thread_position_in_grid]],
;                         ushort tg [[threadgroup_position_in_grid]],
;                         ushort lid [[thread_position_in_threadgroup]])
; {
;     out[gid] = (gid * 0x9e3779b1u) ^ k;
;     ids[gid] = uint(tg) << 16 | lid;
; }
define void @m11_pattern(ptr addrspace(1) noalias captures(none) %out, ptr addrspace(2) noalias readonly captures(none) %k,
                         ptr addrspace(1) noalias captures(none) %ids, i32 %gid, i16 %tg, i16 %lid) local_unnamed_addr #0 {
  %kv = load i32, ptr addrspace(2) %k, align 4
  %h = mul i32 %gid, -1640531535
  %v = xor i32 %h, %kv
  %ix = zext i32 %gid to i64
  %p = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %ix
  store i32 %v, ptr addrspace(1) %p, align 4
  %t = zext i16 %tg to i32
  %ts = shl i32 %t, 16
  %l = zext i16 %lid to i32
  %w = or i32 %ts, %l
  %q = getelementptr inbounds i32, ptr addrspace(1) %ids, i64 %ix
  store i32 %w, ptr addrspace(1) %q, align 4
  ret void
}

; kernel void m11_reduce(device const uint *in [[buffer(0)]], device uint *out [[buffer(1)]],
;                        threadgroup uint *tgm [[threadgroup(0)]],
;                        uint gid [[thread_position_in_grid]],
;                        ushort lid [[thread_index_in_threadgroup]],
;                        ushort tg [[threadgroup_position_in_grid]],
;                        ushort n [[threads_per_threadgroup]])
; {
;     tgm[lid] = in[gid] * 3u + 1u;
;     threadgroup_barrier(mem_flags::mem_threadgroup);
;     if (lid == 0) {
;         uint s = 0;
;         for (ushort i = 0; i < n; i++)
;             s += tgm[i];
;         out[tg] = s;
;     }
; }
define void @m11_reduce(ptr addrspace(1) noalias readonly captures(none) %in, ptr addrspace(1) noalias captures(none) %out,
                        ptr addrspace(3) noalias captures(none) %tgm, i32 %gid, i16 %lid, i16 %tg, i16 %n) local_unnamed_addr #1 {
entry:
  %gx = zext i32 %gid to i64
  %pin = getelementptr inbounds i32, ptr addrspace(1) %in, i64 %gx
  %x = load i32, ptr addrspace(1) %pin, align 4
  %x3 = mul i32 %x, 3
  %y = add i32 %x3, 1
  %lx = zext i16 %lid to i64
  %pl = getelementptr inbounds i32, ptr addrspace(3) %tgm, i64 %lx
  store i32 %y, ptr addrspace(3) %pl, align 4
  tail call void @air.wg.barrier(i32 2, i32 1) #2
  %first = icmp eq i16 %lid, 0
  br i1 %first, label %head, label %done

head:
  %any = icmp ugt i16 %n, 0
  br i1 %any, label %loop, label %store

loop:
  %i = phi i16 [ 0, %head ], [ %i1, %loop ]
  %s = phi i32 [ 0, %head ], [ %s1, %loop ]
  %ix = zext i16 %i to i64
  %pi = getelementptr inbounds i32, ptr addrspace(3) %tgm, i64 %ix
  %e = load i32, ptr addrspace(3) %pi, align 4
  %s1 = add i32 %s, %e
  %i1 = add nuw i16 %i, 1
  %more = icmp ult i16 %i1, %n
  br i1 %more, label %loop, label %store

store:
  %sum = phi i32 [ 0, %head ], [ %s1, %loop ]
  %tx = zext i16 %tg to i64
  %po = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %tx
  store i32 %sum, ptr addrspace(1) %po, align 4
  br label %done

done:
  ret void
}

; kernel void m11_image(texture2d<float, access::read> src [[texture(0)]],
;                       texture2d<float, access::write> dst [[texture(1)]],
;                       uint2 gid [[thread_position_in_grid]])
; {
;     float4 c = src.read(gid);
;     dst.write(float4(c.z, c.y, c.x, 1.0f - c.w), gid);
; }
define void @m11_image(ptr addrspace(1) %src, ptr addrspace(1) %dst, <2 x i32> %gid) local_unnamed_addr #0 {
  %r = tail call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) readonly captures(none) %src, <2 x i32> %gid, i32 0, i32 0) #3
  %c = extractvalue { <4 x float>, i8 } %r, 0
  %a = extractelement <4 x float> %c, i64 3
  %ia = fsub float 1.000000e+00, %a
  %sw = shufflevector <4 x float> %c, <4 x float> undef, <4 x i32> <i32 2, i32 1, i32 0, i32 3>
  %o = insertelement <4 x float> %sw, float %ia, i64 3
  tail call void @air.write_texture_2d.v4f32(ptr addrspace(1) captures(none) %dst, <2 x i32> %gid, <4 x float> %o, i32 0, i32 2) #4
  ret void
}

; kernel void m11_sample(texture2d<float> src [[texture(0)]], sampler s [[sampler(0)]],
;                        device float4 *out [[buffer(0)]], constant float4 &dim [[buffer(1)]],
;                        uint2 gid [[thread_position_in_grid]])
; {   // dim = (1 / width, 1 / height, width, 0)
;     float2 uv = (float2(gid) + 0.5f) * dim.xy;
;     out[gid.y * uint(dim.z) + gid.x] = src.sample(s, uv, level(0));
; }
define void @m11_sample(ptr addrspace(1) %src, ptr addrspace(2) %smp, ptr addrspace(1) noalias captures(none) %out,
                        ptr addrspace(2) noalias readonly captures(none) %dim, <2 x i32> %gid) local_unnamed_addr #0 {
  %d = load <4 x float>, ptr addrspace(2) %dim, align 16
  %gf = tail call fast <2 x float> @air.convert.f.v2f32.u.v2i32(<2 x i32> %gid) #5
  %gh = fadd fast <2 x float> %gf, <float 5.000000e-01, float 5.000000e-01>
  %dxy = shufflevector <4 x float> %d, <4 x float> undef, <2 x i32> <i32 0, i32 1>
  %uv = fmul fast <2 x float> %gh, %dxy
  %r = tail call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) readonly captures(none) %src, ptr addrspace(2) readonly captures(none) %smp, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 true, float 0.000000e+00, float 0.000000e+00, i32 0) #3
  %c = extractvalue { <4 x float>, i8 } %r, 0
  %wf = extractelement <4 x float> %d, i64 2
  %w = tail call i32 @air.convert.u.i32.f.f32(float %wf) #5
  %gx = extractelement <2 x i32> %gid, i64 0
  %gy = extractelement <2 x i32> %gid, i64 1
  %row = mul i32 %gy, %w
  %ix = add i32 %row, %gx
  %ix64 = zext i32 %ix to i64
  %p = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 %ix64
  store <4 x float> %c, ptr addrspace(1) %p, align 16
  ret void
}

declare void @air.wg.barrier(i32, i32) local_unnamed_addr #2
declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) readonly captures(none), <2 x i32>, i32, i32) local_unnamed_addr #3
declare void @air.write_texture_2d.v4f32(ptr addrspace(1) captures(none), <2 x i32>, <4 x float>, i32, i32) local_unnamed_addr #4
declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) readonly captures(none), ptr addrspace(2) readonly captures(none), <2 x float>, i1, <2 x i32>, i1, float, float, i32) local_unnamed_addr #3
declare <2 x float> @air.convert.f.v2f32.u.v2i32(<2 x i32>) local_unnamed_addr #5
declare i32 @air.convert.u.i32.f.f32(float) local_unnamed_addr #5

attributes #0 = { nounwind "frame-pointer"="all" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "unsafe-fp-math"="true" }
attributes #1 = { convergent nounwind "frame-pointer"="all" "no-infs-fp-math"="true" "no-nans-fp-math"="true" "no-signed-zeros-fp-math"="true" "no-trapping-math"="true" "unsafe-fp-math"="true" }
attributes #2 = { convergent nounwind }
attributes #3 = { convergent nounwind memory(argmem: read) }
attributes #4 = { nounwind memory(argmem: readwrite) }
attributes #5 = { nounwind memory(none) }

!llvm.module.flags = !{!0, !1, !2, !3, !4, !5, !6}
!air.version = !{!7}
!air.language_version = !{!8}
!air.compile_options = !{!9, !10}
!air.kernel = !{!20, !30, !40, !50}

!0 = !{i32 7, !"air.max_device_buffers", i32 31}
!1 = !{i32 7, !"air.max_constant_buffers", i32 31}
!2 = !{i32 7, !"air.max_threadgroup_buffers", i32 31}
!3 = !{i32 7, !"air.max_textures", i32 128}
!4 = !{i32 7, !"air.max_read_write_textures", i32 8}
!5 = !{i32 7, !"air.max_samplers", i32 16}
!6 = !{i32 1, !"wchar_size", i32 4}
!7 = !{i32 2, i32 5, i32 0}
!8 = !{!"Metal", i32 3, i32 0, i32 0}
!9 = !{!"air.compile.denorms_disable"}
!10 = !{!"air.compile.fast_math_enable"}

!20 = !{ptr @m11_pattern, !21, !22}
!21 = !{}
!22 = !{!23, !24, !25, !26, !27, !28}
!23 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!24 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"k"}
!25 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"ids"}
!26 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
!27 = !{i32 4, !"air.threadgroup_position_in_grid", !"air.arg_type_name", !"ushort", !"air.arg_name", !"tg"}
!28 = !{i32 5, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"ushort", !"air.arg_name", !"lid"}

!30 = !{ptr @m11_reduce, !21, !31}
!31 = !{!32, !33, !34, !35, !36, !37, !38}
!32 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"in"}
!33 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!34 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 3, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"tgm"}
!35 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
!36 = !{i32 4, !"air.thread_index_in_threadgroup", !"air.arg_type_name", !"ushort", !"air.arg_name", !"lid"}
!37 = !{i32 5, !"air.threadgroup_position_in_grid", !"air.arg_type_name", !"ushort", !"air.arg_name", !"tg"}
!38 = !{i32 6, !"air.threads_per_threadgroup", !"air.arg_type_name", !"ushort", !"air.arg_name", !"n"}

!40 = !{ptr @m11_image, !21, !41}
!41 = !{!42, !43, !44}
!42 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, read>", !"air.arg_name", !"src"}
!43 = !{i32 1, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, write>", !"air.arg_name", !"dst"}
!44 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}

!50 = !{ptr @m11_sample, !21, !51}
!51 = !{!52, !53, !54, !55, !56}
!52 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"src"}
!53 = !{i32 1, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"s"}
!54 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!55 = !{i32 3, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"dim"}
!56 = !{i32 4, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
