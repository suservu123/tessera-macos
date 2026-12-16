#![forbid(unsafe_code)]

use serde_json::{Value, json};
use std::path::{Path, PathBuf};

#[cfg(unix)]
fn stat_max_timestamp_and_size(meta: &std::fs::Metadata) -> (f64, u64) {
    use std::os::unix::fs::MetadataExt;
    #[expect(
        clippy::cast_precision_loss,
        reason = "matches CPython os.stat_result float st_atime/st_mtime"
    )]
    let atime = (meta.atime() as f64) + 1e-9 * (meta.atime_nsec() as f64);
    #[expect(
        clippy::cast_precision_loss,
        reason = "matches CPython os.stat_result float st_atime/st_mtime"
    )]
    let mtime = (meta.mtime() as f64) + 1e-9 * (meta.mtime_nsec() as f64);
    let ts = if mtime > atime { mtime } else { atime };
    (ts, meta.size())
}

#[cfg(not(unix))]
fn stat_max_timestamp_and_size(meta: &std::fs::Metadata) -> (f64, u64) {
    let to_secs = |t: std::io::Result<std::time::SystemTime>| -> f64 {
        t.ok()
            .and_then(|s| s.duration_since(std::time::UNIX_EPOCH).ok())
            .map_or(0.0, |d| d.as_secs_f64())
    };
    let atime = to_secs(meta.accessed());
    let mtime = to_secs(meta.modified());
    let ts = if mtime > atime { mtime } else { atime };
    (ts, meta.len())
}

fn normalize_py_path(root: &Path) -> PathBuf {
    #[cfg(unix)]
    {
        use std::os::unix::ffi::{OsStrExt, OsStringExt};
        let raw = root.as_os_str().as_bytes();
        if raw.is_empty() {
            return PathBuf::from(".");
        }
        let abs = raw.first() == Some(&b'/');

        let double_slash = raw.starts_with(b"//") && raw.get(2) != Some(&b'/');
        let mut parts: Vec<&[u8]> = Vec::new();
        for seg in raw.split(|&b| b == b'/') {
            if seg.is_empty() || seg == b"." {
                continue;
            }
            parts.push(seg);
        }
        if parts.is_empty() {
            let root_str = if double_slash {
                "//"
            } else if abs {
                "/"
            } else {
                "."
            };
            return PathBuf::from(root_str);
        }
        let mut out = Vec::with_capacity(raw.len());
        if double_slash {
            out.extend_from_slice(b"//");
        } else if abs {
            out.push(b'/');
        }
        for (idx, seg) in parts.iter().enumerate() {
            if idx > 0 {
                out.push(b'/');
            }
            out.extend_from_slice(seg);
        }
        PathBuf::from(std::ffi::OsString::from_vec(out))
    }
    #[cfg(not(unix))]
    {
        if root.as_os_str().is_empty() {
            PathBuf::from(".")
        } else {
            root.to_path_buf()
        }
    }
}

fn py_join(dir: &Path, name: &std::ffi::OsStr) -> PathBuf {
    if dir == Path::new(".") {
        PathBuf::from(name)
    } else {
        dir.join(name)
    }
}

fn encode_path_marker(path: &Path) -> Value {
    #[cfg(unix)]
    {
        use std::os::unix::ffi::OsStrExt;
        let bytes = path.as_os_str().as_bytes();
        match std::str::from_utf8(bytes) {
            Ok(text) => json!({ "$path": text }),
            Err(_) => {
                let arr: Vec<Value> = bytes.iter().copied().map(Value::from).collect();
                json!({ "$path": { "$bytes": arr } })
            }
        }
    }
    #[cfg(not(unix))]
    {
        json!({ "$path": path.to_string_lossy() })
    }
}

fn walk_dir_like_python(dir: &Path, items: &mut Vec<Value>) {
    let Ok(rd) = std::fs::read_dir(dir) else {
        return;
    };
    let mut subdirs: Vec<PathBuf> = Vec::new();
    let mut files: Vec<std::ffi::OsString> = Vec::new();
    for entry_res in rd {
        let Ok(entry) = entry_res else {
            continue;
        };
        let is_real_dir = entry
            .file_type()
            .is_ok_and(|ft| !ft.is_symlink() && ft.is_dir());
        if is_real_dir {
            subdirs.push(py_join(dir, &entry.file_name()));
        } else {
            files.push(entry.file_name());
        }
    }
    for fname in files {
        let p = py_join(dir, &fname);
        if let Ok(meta) = std::fs::metadata(&p)
            && meta.is_file()
        {
            let (ts, size) = stat_max_timestamp_and_size(&meta);
            items.push(json!({
                "$tuple": [ts, size, encode_path_marker(&p)]
            }));
        }
    }
    for sub in subdirs {
        walk_dir_like_python(&sub, items);
    }
}

pub fn scan_files(root: PathBuf) -> Result<Vec<Value>, String> {
    let norm = normalize_py_path(&root);
    let mut items = Vec::new();
    let Ok(root_meta) = std::fs::metadata(&norm) else {
        return Ok(items);
    };
    if !root_meta.is_dir() {
        return Ok(items);
    }
    walk_dir_like_python(&norm, &mut items);
    Ok(items)
}

fn format_one_decimal_ties_to_even(val: f64) -> String {
    let negative = val.is_sign_negative();
    let bits = val.to_bits();
    let exp_bits = ((bits >> 52) & 0x7ff) as i32;
    let mant_bits = bits & ((1u64 << 52) - 1);
    if exp_bits == 0 && mant_bits == 0 {
        return if negative {
            "-0.0".to_string()
        } else {
            "0.0".to_string()
        };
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
    let sign = if negative { "-" } else { "" };
    format!("{sign}{}.{}", tenths / 10, tenths % 10)
}

pub fn format_mb(nbytes: i64) -> Result<String, String> {
    #[expect(
        clippy::cast_precision_loss,
        reason = "matches Python float true-division nbytes / (1024 * 1024)"
    )]
    let mb = (nbytes as f64) / (1024.0 * 1024.0);
    Ok(format!("{} MB", format_one_decimal_ties_to_even(mb)))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn format_mb_matches_python_ties_to_even_and_neg_zero() {
        assert_eq!(format_mb(0), Ok("0.0 MB".to_string()));
        assert_eq!(format_mb(-1), Ok("-0.0 MB".to_string()));
        assert_eq!(format_mb(262_144), Ok("0.2 MB".to_string()));
        assert_eq!(format_mb(786_432), Ok("0.8 MB".to_string()));
        assert_eq!(format_mb(1_572_864), Ok("1.5 MB".to_string()));
        assert_eq!(format_mb(i64::MAX), Ok("8796093022208.0 MB".to_string()));
        assert_eq!(format_mb(i64::MIN), Ok("-8796093022208.0 MB".to_string()));
    }

    #[test]
    fn normalize_py_path_matches_pathlib() {
        assert_eq!(normalize_py_path(Path::new("")), PathBuf::from("."));
        assert_eq!(
            normalize_py_path(Path::new("./a//b/")),
            PathBuf::from("a/b")
        );
        assert_eq!(
            normalize_py_path(Path::new("//a/b/")),
            PathBuf::from("//a/b")
        );
        assert_eq!(
            normalize_py_path(Path::new("///a/b/")),
            PathBuf::from("/a/b")
        );
        assert_eq!(
            py_join(Path::new("."), std::ffi::OsStr::new("x.bin")),
            PathBuf::from("x.bin")
        );
    }
}
