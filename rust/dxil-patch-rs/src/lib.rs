pub mod port;

mod __rust_anything_c_abi {

    pub(super) fn bytes<'a>(ptr: *const u8, len: usize) -> &'a [u8] {
        if ptr.is_null() || len == 0 || len > isize::MAX as usize {
            return &[];
        }

        unsafe { std::slice::from_raw_parts(ptr, len) }
    }

    pub(super) fn bytes_mut<'a>(ptr: *mut u8, len: usize) -> &'a mut [u8] {
        if ptr.is_null() || len == 0 || len > isize::MAX as usize {
            return &mut [];
        }

        unsafe { std::slice::from_raw_parts_mut(ptr, len) }
    }

    pub(super) fn out<'a, T>(ptr: *mut T) -> Option<&'a mut T> {

        unsafe { ptr.as_mut() }
    }

    pub(super) fn len<T: TryInto<usize>>(n: T) -> usize {
        n.try_into().unwrap_or(0)
    }
}

#[cfg(not(feature = "shadow"))]

#[unsafe(no_mangle)]
pub extern "C" fn dxil_seam_uses_cull_distance(
    code: *const u8,
    code_len: usize,
) -> std::ffi::c_int {
    port::dxil_seam_uses_cull_distance(crate::__rust_anything_c_abi::bytes(
        code.cast::<u8>(),
        crate::__rust_anything_c_abi::len(code_len),
    ))
}

#[unsafe(no_mangle)]
pub extern "C" fn rust_anything_dxil_seam_uses_cull_distance(
    code: *const u8,
    code_len: usize,
) -> std::ffi::c_int {
    port::dxil_seam_uses_cull_distance(crate::__rust_anything_c_abi::bytes(
        code.cast::<u8>(),
        crate::__rust_anything_c_abi::len(code_len),
    ))
}

#[cfg(not(feature = "shadow"))]

#[unsafe(no_mangle)]
pub extern "C" fn dxil_seam_uses_i64_atomics(code: *const u8, code_len: usize) -> std::ffi::c_int {
    port::dxil_seam_uses_i64_atomics(crate::__rust_anything_c_abi::bytes(
        code.cast::<u8>(),
        crate::__rust_anything_c_abi::len(code_len),
    ))
}

#[unsafe(no_mangle)]
pub extern "C" fn rust_anything_dxil_seam_uses_i64_atomics(
    code: *const u8,
    code_len: usize,
) -> std::ffi::c_int {
    port::dxil_seam_uses_i64_atomics(crate::__rust_anything_c_abi::bytes(
        code.cast::<u8>(),
        crate::__rust_anything_c_abi::len(code_len),
    ))
}

#[cfg(not(feature = "shadow"))]

#[unsafe(no_mangle)]
pub extern "C" fn dxil_seam_uses_tex_uav(code: *const u8, code_len: usize) -> std::ffi::c_int {
    port::dxil_seam_uses_tex_uav(crate::__rust_anything_c_abi::bytes(
        code.cast::<u8>(),
        crate::__rust_anything_c_abi::len(code_len),
    ))
}

#[unsafe(no_mangle)]
pub extern "C" fn rust_anything_dxil_seam_uses_tex_uav(
    code: *const u8,
    code_len: usize,
) -> std::ffi::c_int {
    port::dxil_seam_uses_tex_uav(crate::__rust_anything_c_abi::bytes(
        code.cast::<u8>(),
        crate::__rust_anything_c_abi::len(code_len),
    ))
}

#[cfg(not(feature = "shadow"))]

#[unsafe(no_mangle)]
pub extern "C" fn dxil_seam_uses_typed_buffers(
    code: *const u8,
    code_len: usize,
) -> std::ffi::c_int {
    port::dxil_seam_uses_typed_buffers(crate::__rust_anything_c_abi::bytes(
        code.cast::<u8>(),
        crate::__rust_anything_c_abi::len(code_len),
    ))
}

#[unsafe(no_mangle)]
pub extern "C" fn rust_anything_dxil_seam_uses_typed_buffers(
    code: *const u8,
    code_len: usize,
) -> std::ffi::c_int {
    port::dxil_seam_uses_typed_buffers(crate::__rust_anything_c_abi::bytes(
        code.cast::<u8>(),
        crate::__rust_anything_c_abi::len(code_len),
    ))
}

#[cfg(not(feature = "shadow"))]

#[unsafe(no_mangle)]
pub extern "C" fn dxil_seam_rewrite_cull(
    ir: *const u8,
    ir_len: usize,
    out: *mut u8,
    out_len: usize,
    written: *mut usize,
) -> std::ffi::c_int {
    port::dxil_seam_rewrite_cull(
        crate::__rust_anything_c_abi::bytes(
            ir.cast::<u8>(),
            crate::__rust_anything_c_abi::len(ir_len),
        ),
        crate::__rust_anything_c_abi::bytes_mut(
            out.cast::<u8>(),
            crate::__rust_anything_c_abi::len(out_len),
        ),
        crate::__rust_anything_c_abi::out(written),
    )
}

#[unsafe(no_mangle)]
pub extern "C" fn rust_anything_dxil_seam_rewrite_cull(
    ir: *const u8,
    ir_len: usize,
    out: *mut u8,
    out_len: usize,
    written: *mut usize,
) -> std::ffi::c_int {
    port::dxil_seam_rewrite_cull(
        crate::__rust_anything_c_abi::bytes(
            ir.cast::<u8>(),
            crate::__rust_anything_c_abi::len(ir_len),
        ),
        crate::__rust_anything_c_abi::bytes_mut(
            out.cast::<u8>(),
            crate::__rust_anything_c_abi::len(out_len),
        ),
        crate::__rust_anything_c_abi::out(written),
    )
}

#[cfg(not(feature = "shadow"))]

#[unsafe(no_mangle)]
pub extern "C" fn dxil_seam_rewrite_const_div(
    ir: *const u8,
    ir_len: usize,
    out: *mut u8,
    out_len: usize,
    written: *mut usize,
) -> std::ffi::c_int {
    port::dxil_seam_rewrite_const_div(
        crate::__rust_anything_c_abi::bytes(
            ir.cast::<u8>(),
            crate::__rust_anything_c_abi::len(ir_len),
        ),
        crate::__rust_anything_c_abi::bytes_mut(
            out.cast::<u8>(),
            crate::__rust_anything_c_abi::len(out_len),
        ),
        crate::__rust_anything_c_abi::out(written),
    )
}

#[unsafe(no_mangle)]
pub extern "C" fn rust_anything_dxil_seam_rewrite_const_div(
    ir: *const u8,
    ir_len: usize,
    out: *mut u8,
    out_len: usize,
    written: *mut usize,
) -> std::ffi::c_int {
    port::dxil_seam_rewrite_const_div(
        crate::__rust_anything_c_abi::bytes(
            ir.cast::<u8>(),
            crate::__rust_anything_c_abi::len(ir_len),
        ),
        crate::__rust_anything_c_abi::bytes_mut(
            out.cast::<u8>(),
            crate::__rust_anything_c_abi::len(out_len),
        ),
        crate::__rust_anything_c_abi::out(written),
    )
}

#[cfg(not(feature = "shadow"))]

#[unsafe(no_mangle)]
pub extern "C" fn dxil_seam_rewrite_ps_returns(
    ir: *const u8,
    ir_len: usize,
    out: *mut u8,
    out_len: usize,
    written: *mut usize,
) -> std::ffi::c_int {
    port::dxil_seam_rewrite_ps_returns(
        crate::__rust_anything_c_abi::bytes(
            ir.cast::<u8>(),
            crate::__rust_anything_c_abi::len(ir_len),
        ),
        crate::__rust_anything_c_abi::bytes_mut(
            out.cast::<u8>(),
            crate::__rust_anything_c_abi::len(out_len),
        ),
        crate::__rust_anything_c_abi::out(written),
    )
}

#[unsafe(no_mangle)]
pub extern "C" fn rust_anything_dxil_seam_rewrite_ps_returns(
    ir: *const u8,
    ir_len: usize,
    out: *mut u8,
    out_len: usize,
    written: *mut usize,
) -> std::ffi::c_int {
    port::dxil_seam_rewrite_ps_returns(
        crate::__rust_anything_c_abi::bytes(
            ir.cast::<u8>(),
            crate::__rust_anything_c_abi::len(ir_len),
        ),
        crate::__rust_anything_c_abi::bytes_mut(
            out.cast::<u8>(),
            crate::__rust_anything_c_abi::len(out_len),
        ),
        crate::__rust_anything_c_abi::out(written),
    )
}
