; M5 triangle VS: position from the vertex id (VFD_CONTROL_1 REGID4VTX = r1.x), no buffers.
; vid 0,1,2 -> (-1,-1) (0,1) (1,-1); x = f - 1, y = 1 - 2|x|. 3 instructions between dependent ALU ops (a5xx).
mov.f32f32 r1.y, (1.000000)
mov.f32f32 r1.z, (-2.000000)
cov.u32f32 r1.w, r1.x
mov.f32f32 r0.z, (0.000000)
mov.f32f32 r0.w, (1.000000)
nop
add.f r0.x, r1.w, (neg)r1.y
nop
nop
nop
mul.f r1.z, (abs)r0.x, r1.z
nop
nop
nop
add.f r0.y, r1.z, r1.y
end
