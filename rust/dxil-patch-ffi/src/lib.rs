use std::ffi::{c_char, c_int, c_void};
use std::mem::ManuallyDrop;

#[repr(C)]
pub struct DxilRsBuf {
    pub ptr: *mut u8,
    pub len: usize,
    pub cap: usize,
}

impl DxilRsBuf {
    fn clear(&mut self) {
        self.ptr = std::ptr::null_mut();
        self.len = 0;
        self.cap = 0;
    }

    fn set_from_vec(&mut self, v: Vec<u8>) {
        let mut md = ManuallyDrop::new(v);
        self.ptr = md.as_mut_ptr();
        self.len = md.len();
        self.cap = md.capacity();
    }
}

fn slice_from_raw<'a>(ptr: *const u8, len: usize) -> &'a [u8] {
    if ptr.is_null() || len == 0 || len > isize::MAX as usize {
        &[]
    } else {

        unsafe { std::slice::from_raw_parts(ptr, len) }
    }
}

fn call_seam_rewrite(
    f: fn(&[u8], &mut [u8], Option<&mut usize>) -> c_int,
    ir: &[u8],
    initial_cap: usize,
) -> (c_int, Option<Vec<u8>>) {
    let mut buf = vec![0u8; initial_cap];
    let mut written = 0usize;
    let n = f(ir, &mut buf, Some(&mut written));
    if n <= 0 {
        return (n, None);
    }
    if written <= buf.len() {
        buf.truncate(written);
        return (n, Some(buf));
    }
    let mut exact = vec![0u8; written];
    let mut written2 = 0usize;
    let n2 = f(ir, &mut exact, Some(&mut written2));
    exact.truncate(written2.min(exact.len()));
    (n2, Some(exact))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn dxil_rs_buf_free(buf: *mut DxilRsBuf) {

    unsafe {
        let Some(b) = buf.as_mut() else {
            return;
        };
        if !b.ptr.is_null() && b.cap > 0 {
            drop(Vec::from_raw_parts(b.ptr, b.len, b.cap));
        }
        b.clear();
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn dxil_rs_uses_cull_distance(code: *const c_void, size: usize) -> bool {
    dxil_patch_rs::port::dxil_seam_uses_cull_distance(slice_from_raw(code.cast::<u8>(), size)) != 0
}

#[unsafe(no_mangle)]
pub extern "C" fn dxil_rs_uses_i64_atomics(code: *const c_void, size: usize) -> bool {
    dxil_patch_rs::port::dxil_seam_uses_i64_atomics(slice_from_raw(code.cast::<u8>(), size)) != 0
}

#[unsafe(no_mangle)]
pub extern "C" fn dxil_rs_uses_tex_uav(code: *const c_void, size: usize) -> bool {
    dxil_patch_rs::port::dxil_seam_uses_tex_uav(slice_from_raw(code.cast::<u8>(), size)) != 0
}

#[unsafe(no_mangle)]
pub extern "C" fn dxil_rs_uses_typed_buffers(code: *const c_void, size: usize) -> bool {
    dxil_patch_rs::port::dxil_seam_uses_typed_buffers(slice_from_raw(code.cast::<u8>(), size)) != 0
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn dxil_rs_rewrite_cull(
    ir: *const c_char,
    ir_len: usize,
    out_ir: *mut DxilRsBuf,
) -> c_int {
    let out_opt = unsafe { out_ir.as_mut() };
    if let Some(o) = out_opt {
        o.clear();
        let bytes = slice_from_raw(ir.cast::<u8>(), ir_len);
        let (n, vec_opt) = call_seam_rewrite(
            dxil_patch_rs::port::dxil_seam_rewrite_cull,
            bytes,
            bytes.len(),
        );
        if let Some(v) = vec_opt {
            o.set_from_vec(v);
        }
        n
    } else {
        let bytes = slice_from_raw(ir.cast::<u8>(), ir_len);
        dxil_patch_rs::port::dxil_seam_rewrite_cull(bytes, &mut [], None)
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn dxil_rs_rewrite_const_div(
    ir: *const c_char,
    ir_len: usize,
    out_ir: *mut DxilRsBuf,
) -> c_int {
    let bytes = slice_from_raw(ir.cast::<u8>(), ir_len);
    let cap = bytes.len().saturating_add(512);
    let (n, vec_opt) =
        call_seam_rewrite(dxil_patch_rs::port::dxil_seam_rewrite_const_div, bytes, cap);
    if let Some(o) = unsafe { out_ir.as_mut() } {
        o.clear();
        if let Some(v) = vec_opt {
            o.set_from_vec(v);
        }
    }
    n
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn dxil_rs_rewrite_ps_returns(
    ir: *const c_char,
    ir_len: usize,
    out_ir: *mut DxilRsBuf,
) -> c_int {
    let bytes = slice_from_raw(ir.cast::<u8>(), ir_len);
    let cap = bytes.len().saturating_add(512);
    let (n, vec_opt) = call_seam_rewrite(
        dxil_patch_rs::port::dxil_seam_rewrite_ps_returns,
        bytes,
        cap,
    );
    if let Some(o) = unsafe { out_ir.as_mut() } {
        o.clear();
        if let Some(v) = vec_opt {
            o.set_from_vec(v);
        }
    }
    n
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn dxil_rs_rewrite_vsm_earlyz(
    ir: *const c_char,
    ir_len: usize,
    out_ir: *mut DxilRsBuf,
) -> c_int {
    if let Some(o) = unsafe { out_ir.as_mut() } {
        o.clear();
    }
    let bytes = slice_from_raw(ir.cast::<u8>(), ir_len);
    let Ok(s) = std::str::from_utf8(bytes) else {
        return 0;
    };
    let (n, maybe_text) = dxil_ir_passes::rewrite_vsm_earlyz(s);
    if n > 0
        && let (Some(text), Some(o)) = (maybe_text, unsafe { out_ir.as_mut() })
    {
        o.set_from_vec(text.into_bytes());
    }
    n
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn dxil_rs_rewrite_typed(
    ir: *const c_char,
    ir_len: usize,
    out_ir: *mut DxilRsBuf,
    out_err: *mut DxilRsBuf,
) -> c_int {
    if let Some(o) = unsafe { out_ir.as_mut() } {
        o.clear();
    }
    if let Some(e) = unsafe { out_err.as_mut() } {
        e.clear();
    }
    let bytes = slice_from_raw(ir.cast::<u8>(), ir_len);
    let Ok(s) = std::str::from_utf8(bytes) else {
        return 0;
    };
    match dxil_ir_passes::rewrite_typed(s) {
        Ok((n, maybe_text)) => {
            if n > 0
                && let (Some(text), Some(o)) = (maybe_text, unsafe { out_ir.as_mut() })
            {
                o.set_from_vec(text.into_bytes());
            }
            n
        }
        Err(err_msg) => {
            if let Some(e) = unsafe { out_err.as_mut() } {
                e.set_from_vec(err_msg.into_bytes());
            }
            -1
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn dxil_rs_rewrite_logic(
    ir: *const c_char,
    ir_len: usize,
    ops8: *const u32,
    out_ir: *mut DxilRsBuf,
    out_err: *mut DxilRsBuf,
) -> c_int {
    if let Some(o) = unsafe { out_ir.as_mut() } {
        o.clear();
    }
    if let Some(e) = unsafe { out_err.as_mut() } {
        e.clear();
    }
    if ops8.is_null() {
        return 0;
    }
    let ops_arr: [u32; 8] = unsafe {
        let sl = std::slice::from_raw_parts(ops8, 8);
        let mut a = [0u32; 8];
        a.copy_from_slice(sl);
        a
    };
    let bytes = slice_from_raw(ir.cast::<u8>(), ir_len);
    let Ok(s) = std::str::from_utf8(bytes) else {
        return 0;
    };
    match dxil_ir_passes::rewrite_logic(s, &ops_arr) {
        Ok((n, maybe_text)) => {
            if n > 0
                && let (Some(text), Some(o)) = (maybe_text, unsafe { out_ir.as_mut() })
            {
                o.set_from_vec(text.into_bytes());
            }
            n
        }
        Err(err_msg) => {
            if let Some(e) = unsafe { out_err.as_mut() } {
                e.set_from_vec(err_msg.into_bytes());
            }
            -1
        }
    }
}
