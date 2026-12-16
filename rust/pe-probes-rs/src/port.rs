#![forbid(unsafe_code)]

fn u16_le(buf: &[u8], off: usize) -> Option<u16> {
    let bytes: [u8; 2] = buf.get(off..off.checked_add(2)?)?.try_into().ok()?;
    Some(u16::from_le_bytes(bytes))
}

fn u32_le(buf: &[u8], off: usize) -> Option<u32> {
    let bytes: [u8; 4] = buf.get(off..off.checked_add(4)?)?.try_into().ok()?;
    Some(u32::from_le_bytes(bytes))
}

fn u64_le(buf: &[u8], off: usize) -> Option<u64> {
    let bytes: [u8; 8] = buf.get(off..off.checked_add(8)?)?.try_into().ok()?;
    Some(u64::from_le_bytes(bytes))
}

fn find_subslice(haystack: &[u8], needle: &[u8]) -> Option<usize> {
    if needle.is_empty() {
        return Some(0);
    }
    haystack.windows(needle.len()).position(|w| w == needle)
}

fn format_one_decimal_ties_to_even(val: f64) -> String {
    let bits = val.to_bits();
    let exp_bits = ((bits >> 52) & 0x7ff) as i32;
    let mant_bits = bits & ((1u64 << 52) - 1);
    if exp_bits == 0 && mant_bits == 0 {
        return "0.0".to_string();
    }
    let (sig, exp2) = if exp_bits == 0 {
        (mant_bits, -1074i32)
    } else {
        (mant_bits | (1u64 << 52), exp_bits - 1075)
    };
    let num10 = u128::from(sig) * 10;
    let tenths = if exp2 >= 0 {
        num10 << (exp2 as u32)
    } else {
        let shift = (-exp2) as u32;
        if shift >= 128 {
            0u128
        } else {
            let q = num10 >> shift;
            let rem = num10 & ((1u128 << shift) - 1);
            let half = 1u128 << (shift - 1);
            if rem > half || (rem == half && (q & 1) == 1) {
                q + 1
            } else {
                q
            }
        }
    };
    format!("{}.{}", tenths / 10, tenths % 10)
}

pub fn has_dualsense_bytes(data: Vec<u8>) -> Result<bool, String> {
    const UTF16_DS: &[u8] = b"D\0u\0a\0l\0S\0e\0n\0s\0e\0";
    Ok(find_subslice(&data, b"DualSense").is_some() || find_subslice(&data, UTF16_DS).is_some())
}

fn pe_uses_mscoree_slice(data: &[u8]) -> Option<bool> {
    if data.len() < 0x40 || data.get(..2) != Some(b"MZ") {
        return Some(false);
    }
    let pe = usize::try_from(u32_le(data, 0x3c)?).ok()?;
    let opt_pos = pe.checked_add(24)?;
    if opt_pos > data.len() || data.get(pe..pe + 4) != Some(b"PE\0\0") {
        return Some(false);
    }
    let nsec = usize::from(u16_le(data, pe + 6)?);
    let optsz = usize::from(u16_le(data, pe + 20)?);
    let sec_base = opt_pos.checked_add(optsz)?;
    if optsz < 112 || sec_base > data.len() {
        return Some(false);
    }
    let opt = data.get(opt_pos..sec_base)?;
    let (dd_off, ndd_off) = match u16_le(opt, 0)? {
        0x20B => (112usize, 108usize),
        0x10B => (96usize, 92usize),
        _ => return Some(false),
    };
    let num_dd = u32_le(opt, ndd_off)?;
    let imp_rva = if num_dd > 1 && dd_off + 16 <= opt.len() {
        u64::from(u32_le(opt, dd_off + 8)?)
    } else {
        0
    };
    let clr_rva = if num_dd > 14 && dd_off + 120 <= opt.len() {
        u32_le(opt, dd_off + 112)?
    } else {
        0
    };
    if clr_rva != 0 {
        return Some(true);
    }
    if imp_rva == 0 {
        return Some(false);
    }

    let mut secs = Vec::with_capacity(nsec.min(256));
    for i in 0..nsec {
        let Some(sh_off) = sec_base.checked_add(i.checked_mul(40)?) else {
            break;
        };
        if sh_off.checked_add(40).is_none_or(|end| end > data.len()) {
            break;
        }
        let vsz = u64::from(u32_le(data, sh_off + 8)?);
        let va = u64::from(u32_le(data, sh_off + 12)?);
        let rsz = u64::from(u32_le(data, sh_off + 16)?);
        let raw = u64::from(u32_le(data, sh_off + 20)?);
        secs.push((va, vsz, raw, rsz));
    }

    let r2o = |rva: u64| -> Option<usize> {
        for &(va, vsz, raw, rsz) in &secs {
            if rva >= va && rva < va + vsz.max(rsz) {
                return usize::try_from(raw + (rva - va)).ok();
            }
        }
        None
    };

    let off = r2o(imp_rva)?;
    for i in 0..512usize {
        let Some(d_off) = off.checked_add(i * 20) else {
            break;
        };
        if d_off.checked_add(20).is_none_or(|end| end > data.len()) {
            break;
        }
        let name_rva = u64::from(u32_le(data, d_off + 12)?);
        if name_rva == 0 {
            break;
        }
        let Some(noff) = r2o(name_rva) else {
            continue;
        };
        if noff >= data.len() {
            continue;
        }
        let cap_end = data.len().min(noff.saturating_add(64));
        let chunk = &data[noff..cap_end];
        let end = chunk.iter().position(|&b| b == 0).unwrap_or(chunk.len());
        if chunk[..end].eq_ignore_ascii_case(b"mscoree.dll") {
            return Some(true);
        }
    }
    Some(false)
}

pub fn pe_uses_mscoree(data: Vec<u8>) -> Result<bool, String> {
    Ok(pe_uses_mscoree_slice(&data).unwrap_or(false))
}

fn pe_malloc_compact_slice(data: &[u8]) -> Option<String> {
    if data.len() < 0x40 || data.get(..2) != Some(b"MZ") {
        return Some(String::new());
    }
    let pe = usize::try_from(u32_le(data, 0x3c)?).ok()?;
    let opt_pos = pe.checked_add(24)?;
    if opt_pos > data.len() || data.get(pe..pe + 4) != Some(b"PE\0\0") {
        return Some(String::new());
    }
    let optsz = usize::from(u16_le(data, pe + 20)?);
    let chars = u16_le(data, pe + 22)?;
    let read_len = optsz.min(256);
    let opt_end = opt_pos.checked_add(read_len)?;
    if read_len < 160 || opt_end > data.len() {
        return Some(String::new());
    }
    let opt = data.get(opt_pos..opt_end)?;
    if u16_le(opt, 0)? != 0x20B {
        return Some(String::new());
    }
    let imgbase = u64_le(opt, 24)?;
    let imgsz = u32_le(opt, 56)?;
    let num_dd = u32_le(opt, 108)?;
    let (reloc_rva, reloc_sz) = if num_dd > 5 {
        (u32_le(opt, 152)?, u32_le(opt, 156)?)
    } else {
        (0, 0)
    };
    let min_imgsz = 16u32 * 1024 * 1024;
    if imgbase >= 0x1_0000_0000
        && imgsz >= min_imgsz
        && ((chars & 1) != 0 || reloc_rva == 0 || reloc_sz == 0)
    {
        let mb = f64::from(imgsz) / (1024.0 * 1024.0);
        return Some(format!("{} MB", format_one_decimal_ties_to_even(mb)));
    }
    Some(String::new())
}

pub fn pe_malloc_compact_mb(data: Vec<u8>) -> Result<String, String> {
    Ok(pe_malloc_compact_slice(&data).unwrap_or_default())
}

fn pe_is_32bit_slice(data: &[u8]) -> Option<bool> {
    if data.len() < 0x40 || data.get(..2) != Some(b"MZ") {
        return Some(false);
    }
    let pe = usize::try_from(u32_le(data, 0x3c)?).ok()?;
    let end = pe.checked_add(26)?;
    if end > data.len() || data.get(pe..pe + 4) != Some(b"PE\0\0") {
        return Some(false);
    }
    Some(u16_le(data, pe + 24)? == 0x10B)
}

pub fn pe_is_32bit(data: Vec<u8>) -> Result<bool, String> {
    Ok(pe_is_32bit_slice(&data).unwrap_or(false))
}

pub fn ags_version_str(data: Vec<u8>) -> Result<String, String> {
    let ms = find_subslice(&data, b"\xbd\x04\xef\xfe")
        .and_then(|j| j.checked_add(8))
        .and_then(|off| u32_le(&data, off))
        .unwrap_or(0);
    Ok(format!("{}.{}", ms >> 16, ms & 0xffff))
}

pub fn vi_fonts_reg_bytes() -> Result<Vec<u8>, String> {
    let subs = [
        ("Segoe UI", "Helvetica Neue"),
        ("Calibri", "Arial"),
        ("Cambria", "Times New Roman"),
        ("Consolas", "Menlo"),
        ("MS Shell Dlg", "Tahoma"),
        ("MS Shell Dlg 2", "Tahoma"),
        ("MS Sans Serif", "Tahoma"),
    ];
    let mut out = Vec::<String>::with_capacity(24);
    out.push("Windows Registry Editor Version 5.00".to_string());
    out.push(String::new());
    out.push(
        "[HKEY_LOCAL_MACHINE\\Software\\Microsoft\\Windows NT\\CurrentVersion\\FontSubstitutes]"
            .to_string(),
    );
    for (k, v) in subs {
        out.push(format!("\"{k}\"=\"{v}\""));
    }
    out.push(String::new());

    let joined = "Arial.ttf,Arial\0Tahoma.ttf,Tahoma\0Times New Roman.ttf,Times New Roman\0\0";
    let mut hex_parts = Vec::with_capacity(joined.len() * 2);
    for unit in joined.encode_utf16() {
        for b in unit.to_le_bytes() {
            hex_parts.push(format!("{b:02x}"));
        }
    }
    let hex7 = format!("hex(7):{}", hex_parts.join(","));
    out.push(
        "[HKEY_LOCAL_MACHINE\\Software\\Microsoft\\Windows NT\\CurrentVersion\\FontLink\\SystemLink]"
            .to_string(),
    );
    for fam in [
        "Segoe UI",
        "Arial",
        "Tahoma",
        "Times New Roman",
        "Calibri",
        "Verdana",
        "Microsoft Sans Serif",
        "MS Shell Dlg",
        "MS Shell Dlg 2",
    ] {
        out.push(format!("\"{fam}\"={hex7}"));
    }
    out.push(String::new());
    Ok(out.join("\r\n").into_bytes())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn probes_handle_dualsense_ags_and_vi_fonts() {
        assert_eq!(has_dualsense_bytes(b"xxDualSenseyy".to_vec()), Ok(true));
        assert_eq!(has_dualsense_bytes(b"xbox".to_vec()), Ok(false));
        let mut ags = vec![0u8; 24];
        ags[4..8].copy_from_slice(b"\xbd\x04\xef\xfe");
        ags[12..16].copy_from_slice(&(5u32 << 16).to_le_bytes());
        assert_eq!(ags_version_str(ags), Ok("5.0".to_string()));
        let reg = vi_fonts_reg_bytes().unwrap_or_default();
        assert!(reg.starts_with(b"Windows Registry Editor Version 5.00\r\n"));
    }

    #[test]
    fn pe_probes_detect_32bit_clr_and_fixed_base() {
        assert_eq!(pe_is_32bit(Vec::new()), Ok(false));
        let mut pe32 = vec![0u8; 0x80];
        pe32[..2].copy_from_slice(b"MZ");
        pe32[0x3c] = 0x40;
        pe32[0x40..0x44].copy_from_slice(b"PE\0\0");
        pe32[0x58..0x5A].copy_from_slice(&0x10Bu16.to_le_bytes());
        assert_eq!(pe_is_32bit(pe32), Ok(true));

        let mut pe64 = vec![0u8; 0x200];
        pe64[..2].copy_from_slice(b"MZ");
        pe64[0x3c] = 0x40;
        pe64[0x40..0x44].copy_from_slice(b"PE\0\0");
        pe64[0x54..0x56].copy_from_slice(&0xF0u16.to_le_bytes());
        pe64[0x56..0x58].copy_from_slice(&1u16.to_le_bytes());
        pe64[0x58..0x5A].copy_from_slice(&0x20Bu16.to_le_bytes());
        pe64[0x58 + 24..0x58 + 32].copy_from_slice(&0x0001_4000_0000_u64.to_le_bytes());
        pe64[0x58 + 56..0x58 + 60].copy_from_slice(&(32u32 * 1024 * 1024).to_le_bytes());
        pe64[0x58 + 108..0x58 + 112].copy_from_slice(&16u32.to_le_bytes());
        pe64[0x58 + 112 + 14 * 8..0x58 + 112 + 14 * 8 + 4]
            .copy_from_slice(&0x2000u32.to_le_bytes());
        assert_eq!(
            pe_malloc_compact_mb(pe64.clone()),
            Ok("32.0 MB".to_string())
        );
        assert_eq!(pe_uses_mscoree(pe64), Ok(true));
    }
}
