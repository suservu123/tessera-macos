#![forbid(unsafe_code)]

use std::path::{Path, PathBuf};

fn walk_sum_bytes(dir: &Path, total: &mut i64) {
    let Ok(rd) = std::fs::read_dir(dir) else {
        return;
    };
    let mut subdirs: Vec<PathBuf> = Vec::new();
    let mut files: Vec<PathBuf> = Vec::new();
    for entry_res in rd {
        let Ok(entry) = entry_res else {
            continue;
        };
        let is_real_dir = entry
            .file_type()
            .is_ok_and(|ft| !ft.is_symlink() && ft.is_dir());
        let p = entry.path();
        if is_real_dir {
            subdirs.push(p);
        } else {
            files.push(p);
        }
    }
    for p in files {
        if let Ok(meta) = std::fs::metadata(&p) {
            let sz = i64::try_from(meta.len()).unwrap_or(i64::MAX);
            *total = total.saturating_add(sz);
        }
    }
    for sub in subdirs {
        walk_sum_bytes(&sub, total);
    }
}

pub fn dir_size_bytes(path: PathBuf) -> Result<i64, String> {
    let target = if path.as_os_str().is_empty() {
        PathBuf::from(".")
    } else {
        path
    };
    let Ok(meta) = std::fs::metadata(&target) else {
        return Ok(0);
    };
    if !meta.is_dir() {
        return Ok(0);
    }
    let mut total = 0i64;
    walk_sum_bytes(&target, &mut total);
    Ok(total)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn missing_dir_returns_zero() {
        assert_eq!(
            dir_size_bytes(PathBuf::from("/nonexistent_tessera_dir_12345")),
            Ok(0)
        );
    }
}
