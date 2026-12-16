#![forbid(unsafe_code)]

use serde_json::{Map, Value, json};

const APPLE_M_SORTED: &[(&str, &str, i64, i64, i64, &str)] = &[

    (
        "Apple M1 Ultra",
        "apple m1 ultra",
        3228,
        2064,
        1296,
        "Apple7",
    ),
    (
        "Apple M2 Ultra",
        "apple m2 ultra",
        3504,
        2424,
        1398,
        "Apple8",
    ),
    (
        "Apple M3 Ultra",
        "apple m3 ultra",
        4056,
        2748,
        1380,
        "Apple9",
    ),
    (
        "Apple M4 Ultra",
        "apple m4 ultra",
        4512,
        2592,
        1578,
        "Apple9",
    ),
    (
        "Apple M5 Ultra",
        "apple m5 ultra",
        4650,
        2900,
        1650,
        "Apple10",
    ),

    ("Apple M1 Pro", "apple m1 pro", 3228, 2064, 1296, "Apple7"),
    ("Apple M1 Max", "apple m1 max", 3228, 2064, 1296, "Apple7"),
    ("Apple M2 Pro", "apple m2 pro", 3504, 2424, 1398, "Apple8"),
    ("Apple M2 Max", "apple m2 max", 3504, 2424, 1398, "Apple8"),
    ("Apple M3 Pro", "apple m3 pro", 4056, 2748, 1380, "Apple9"),
    ("Apple M3 Max", "apple m3 max", 4056, 2748, 1380, "Apple9"),
    ("Apple M4 Pro", "apple m4 pro", 4512, 2592, 1578, "Apple9"),
    ("Apple M4 Max", "apple m4 max", 4512, 2592, 1578, "Apple9"),
    ("Apple M5 Pro", "apple m5 pro", 4650, 2900, 1650, "Apple10"),
    ("Apple M5 Max", "apple m5 max", 4650, 2900, 1650, "Apple10"),

    ("Apple M1", "apple m1", 3204, 2064, 1278, "Apple7"),
    ("Apple M2", "apple m2", 3492, 2424, 1398, "Apple8"),
    ("Apple M3", "apple m3", 4056, 2748, 1380, "Apple9"),
    ("Apple M4", "apple m4", 4404, 2892, 1470, "Apple9"),
    ("Apple M5", "apple m5", 4600, 2900, 1620, "Apple10"),
];

fn py_type_name(v: &Value) -> &str {
    match v {
        Value::Null => "NoneType",
        Value::Bool(_) => "bool",
        Value::Number(n) => {
            if n.is_f64() {
                "float"
            } else {
                "int"
            }
        }
        Value::String(_) => "str",
        Value::Array(_) => "list",
        Value::Object(o) => {
            if o.len() == 1
                && let Some((k, _)) = o.iter().next()
            {
                return match k.as_str() {
                    "$int" => "int",
                    "$float" | "$num" => "float",
                    "$tuple" => "tuple",
                    "$set" => "set",
                    "$bytes" => "bytes",
                    "$path" => "PosixPath",
                    "$range" => "range",
                    "$complex" => "complex",
                    "$date" => "date",
                    "$datetime" => "datetime",
                    "$time" => "time",
                    "$timedelta" => "timedelta",
                    "$decimal" => "Decimal",
                    "$fraction" => "Fraction",
                    "$uuid" => "UUID",
                    "$numpy" => "ndarray",
                    "$utf16" | "$codepoints" => "str",
                    _ => "dict",
                };
            }
            if o.len() == 2
                && o.contains_key("attrs")
                && let Some(cls) = o.get("$object").and_then(Value::as_str)
            {
                return cls;
            }
            if o.len() == 2
                && o.contains_key("text")
                && let Some(cls) = o.get("$repr").and_then(Value::as_str)
            {
                return cls;
            }
            "dict"
        }
    }
}

fn extract_lowered_codepoints(v: &Value) -> Option<(Vec<u32>, bool)> {
    match v {
        Value::String(s) => {
            let lowered: Vec<u32> = s
                .chars()
                .flat_map(char::to_lowercase)
                .map(u32::from)
                .collect();
            Some((lowered, !s.is_empty()))
        }
        Value::Object(o) if o.len() == 1 => {
            if let Some(units) = o.get("$utf16").and_then(Value::as_array) {
                let raw: Option<Vec<u16>> = units
                    .iter()
                    .map(|u| u.as_u64().and_then(|n| u16::try_from(n).ok()))
                    .collect();
                let raw = raw?;
                let mut out = Vec::with_capacity(raw.len());
                for item in char::decode_utf16(raw.iter().copied()) {
                    match item {
                        Ok(c) => out.extend(c.to_lowercase().map(u32::from)),
                        Err(unpaired) => out.push(u32::from(unpaired.unpaired_surrogate())),
                    }
                }
                return Some((out, !raw.is_empty()));
            }
            if let Some(pts) = o.get("$codepoints").and_then(Value::as_array) {
                let raw: Option<Vec<u32>> = pts
                    .iter()
                    .map(|u| u.as_u64().and_then(|n| u32::try_from(n).ok()))
                    .collect();
                let raw = raw?;
                let mut out = Vec::with_capacity(raw.len());
                for &cp in &raw {
                    match char::from_u32(cp) {
                        Some(c) => out.extend(c.to_lowercase().map(u32::from)),
                        None => out.push(cp),
                    }
                }
                return Some((out, !raw.is_empty()));
            }
            None
        }
        _ => None,
    }
}

fn contains_ascii(haystack: &[u32], needle: &str) -> bool {
    let nbytes = needle.as_bytes();
    if nbytes.is_empty() {
        return true;
    }
    haystack
        .windows(nbytes.len())
        .any(|w| w.iter().zip(nbytes).all(|(&cp, &b)| cp == u32::from(b)))
}

fn chip_tuple(chip: Value, p_mhz: i64, e_mhz: i64, gpu_mhz: i64, family: &str) -> Value {
    json!({
        "$tuple": [
            chip,
            { "$tuple": [p_mhz, e_mhz, gpu_mhz, family] }
        ]
    })
}

pub fn lookup_chip(brand: Value) -> Result<Value, String> {
    if let Value::Object(ref o) = brand
        && o.len() == 1
        && o.contains_key("$bytes")
    {

        return Err("TypeError: a bytes-like object is required, not 'str'".to_string());
    }
    let Some((lowered, non_empty)) = extract_lowered_codepoints(&brand) else {
        let ty = py_type_name(&brand);
        return Err(format!(
            "AttributeError: '{ty}' object has no attribute 'lower'"
        ));
    };
    for &(name, lower_key, p_mhz, e_mhz, gpu_mhz, family) in APPLE_M_SORTED {
        if contains_ascii(&lowered, lower_key) {
            return Ok(chip_tuple(
                Value::String(name.to_string()),
                p_mhz,
                e_mhz,
                gpu_mhz,
                family,
            ));
        }
    }
    if contains_ascii(&lowered, "apple m") {
        return Ok(chip_tuple(brand, 4600, 2900, 1620, "Apple10+"));
    }
    let fallback_name = if non_empty {
        brand
    } else {
        Value::String("Apple Silicon".to_string())
    };
    Ok(chip_tuple(fallback_name, 3500, 2400, 1400, "Apple"))
}

fn read_u16_le(buf: &[u8], off: u64) -> Option<u64> {
    let start = usize::try_from(off).ok()?;
    let end = start.checked_add(2)?;
    let bytes: [u8; 2] = buf.get(start..end)?.try_into().ok()?;
    Some(u64::from(u16::from_le_bytes(bytes)))
}

fn read_u32_le(buf: &[u8], off: u64) -> Option<u64> {
    let start = usize::try_from(off).ok()?;
    let end = start.checked_add(4)?;
    let bytes: [u8; 4] = buf.get(start..end)?.try_into().ok()?;
    Some(u64::from(u32::from_le_bytes(bytes)))
}

pub fn parse_pe_import_names(buf: &[u8]) -> Vec<String> {
    parse_pe_imports_vec(buf).unwrap_or_default()
}

fn parse_pe_imports_vec(buf: &[u8]) -> Option<Vec<String>> {
    let pe = read_u32_le(buf, 0x3c)?;
    let pe_usize = usize::try_from(pe).ok()?;
    let sig_end = pe_usize.checked_add(4)?;
    if buf.get(pe_usize..sig_end) != Some(b"PE\0\0") {
        return Some(Vec::new());
    }
    let nsec = read_u16_le(buf, pe + 6)?;
    let optsz = read_u16_le(buf, pe + 20)?;
    let opt = pe + 24;
    let magic = read_u16_le(buf, opt)?;
    let dd = opt + if magic == 0x20b { 112 } else { 96 };
    let imp_rva = read_u32_le(buf, dd + 8)?;

    let sec_count = usize::try_from(nsec).ok()?;
    let mut secs = Vec::with_capacity(sec_count.min(256));
    for i in 0..nsec {
        let base = opt + optsz + i * 40 + 8;
        let vsize = read_u32_le(buf, base)?;
        let va = read_u32_le(buf, base + 4)?;
        let rsize = read_u32_le(buf, base + 8)?;
        let raw = read_u32_le(buf, base + 12)?;
        secs.push((vsize, va, rsize, raw));
    }

    let rva_to_off = |rva: u64| -> Option<u64> {
        for &(vsize, va, rsize, raw) in &secs {
            let span = vsize.max(rsize);
            if rva >= va && rva < va + span {
                return Some(rva - va + raw);
            }
        }
        None
    };

    let mut names: Vec<String> = Vec::new();
    let mut cur = rva_to_off(imp_rva);
    let buf_len = u64::try_from(buf.len()).ok()?;
    while let Some(o) = cur {
        if o + 20 > buf_len {
            break;
        }
        let name_rva = read_u32_le(buf, o + 12)?;
        if name_rva == 0 {
            break;
        }
        let Some(n_u64) = rva_to_off(name_rva) else {
            break;
        };
        let n = usize::try_from(n_u64).ok()?;
        let tail = buf.get(n..)?;
        let nul_pos = tail.iter().position(|&b| b == 0)?;
        let dll: String = tail[..nul_pos]
            .iter()
            .flat_map(|&b| char::from(b).to_lowercase())
            .collect();
        if !names.contains(&dll) {
            names.push(dll);
        }
        cur = Some(o + 20);
    }

    Some(names)
}

fn parse_pe_imports(buf: &[u8]) -> Option<Vec<Value>> {
    parse_pe_imports_vec(buf).map(|names| names.into_iter().map(Value::String).collect())
}

pub fn imports(data: Value) -> Result<Value, String> {
    let items = if let Value::Object(ref o) = data
        && o.len() == 1
        && let Some(arr) = o.get("$bytes").and_then(Value::as_array)
    {
        let raw: Option<Vec<u8>> = arr
            .iter()
            .map(|b| b.as_u64().and_then(|v| u8::try_from(v).ok()))
            .collect();
        raw.and_then(|bytes| parse_pe_imports(&bytes))
            .unwrap_or_default()
    } else {
        Vec::new()
    };
    let mut set_obj = Map::with_capacity(1);
    set_obj.insert("$set".to_string(), Value::Array(items));
    Ok(Value::Object(set_obj))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn lookup_chip_matches_longest_and_fallbacks() {
        let pro = lookup_chip(json!("Apple M1 Pro")).ok();
        assert_eq!(
            pro,
            Some(json!({"$tuple": ["Apple M1 Pro", {"$tuple": [3228, 2064, 1296, "Apple7"]}]}))
        );
        let future = lookup_chip(json!("Apple M6 Max")).ok();
        assert_eq!(
            future,
            Some(json!({"$tuple": ["Apple M6 Max", {"$tuple": [4600, 2900, 1620, "Apple10+"]}]}))
        );
        let empty = lookup_chip(json!("")).ok();
        assert_eq!(
            empty,
            Some(json!({"$tuple": ["Apple Silicon", {"$tuple": [3500, 2400, 1400, "Apple"]}]}))
        );
        assert_eq!(
            lookup_chip(Value::Null),
            Err("AttributeError: 'NoneType' object has no attribute 'lower'".to_string())
        );
        assert_eq!(
            lookup_chip(json!({"$bytes": [65, 112, 112, 108, 101]})),
            Err("TypeError: a bytes-like object is required, not 'str'".to_string())
        );
    }

    #[test]
    fn imports_handles_invalid_and_valid_pe() {
        assert_eq!(imports(Value::Null), Ok(json!({"$set": []})));
        assert_eq!(
            imports(json!({"$bytes": [1, 2, 3]})),
            Ok(json!({"$set": []}))
        );

        let mut pe = vec![0u8; 0x240];
        pe[0] = b'M';
        pe[1] = b'Z';
        pe[0x3c] = 0x40;
        pe[0x40..0x44].copy_from_slice(b"PE\0\0");
        pe[0x46] = 1;
        pe[0x54] = 0xF0;
        pe[0x58..0x5A].copy_from_slice(&0x20Bu16.to_le_bytes());
        pe[0x58 + 112 + 8..0x58 + 112 + 12].copy_from_slice(&0x1000u32.to_le_bytes());
        let sec = 0x58 + 0xF0;
        pe[sec + 8..sec + 12].copy_from_slice(&0x40u32.to_le_bytes());
        pe[sec + 12..sec + 16].copy_from_slice(&0x1000u32.to_le_bytes());
        pe[sec + 16..sec + 20].copy_from_slice(&0x40u32.to_le_bytes());
        pe[sec + 20..sec + 24].copy_from_slice(&0x200u32.to_le_bytes());
        pe[0x200 + 12..0x200 + 16].copy_from_slice(&0x1028u32.to_le_bytes());
        pe[0x228..0x232].copy_from_slice(b"D3D12.DLL\0");

        let bytes_val = Value::Array(pe.into_iter().map(Value::from).collect());
        assert_eq!(
            imports(json!({"$bytes": bytes_val})),
            Ok(json!({"$set": ["d3d12.dll"]}))
        );
    }
}
