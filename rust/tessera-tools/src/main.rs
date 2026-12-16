use std::collections::HashSet;
use std::env;
use std::ffi::CString;
use std::fs;
use std::io::{IsTerminal, Read};
use std::os::unix::ffi::OsStrExt;
use std::path::{Path, PathBuf};
use std::process::{Command, ExitCode};
use std::time::{SystemTime, UNIX_EPOCH};

use serde_json::{Map, Value, json};

const API_DLL_NAMES: &[(&str, &str)] = &[
    ("d3d12.dll", "dx12"),
    ("d3d12core.dll", "dx12"),
    ("d3d12rhi.dll", "dx12"),
    ("d3d11.dll", "dx11"),
    ("d3d10.dll", "dx11"),
    ("d3d10_1.dll", "dx11"),
    ("d3d11rhi.dll", "dx11"),
    ("vulkan-1.dll", "vulkan"),
    ("vulkanrhi.dll", "vulkan"),
    ("d3d9.dll", "dx9"),
    ("opengl32.dll", "dx9"),
    ("d3d8.dll", "dx8"),
    ("ddraw.dll", "dx8"),
];

fn contains_ascii_ci(haystack: &[u8], needle_lower: &[u8]) -> bool {
    if needle_lower.is_empty() {
        return true;
    }
    if haystack.len() < needle_lower.len() {
        return false;
    }
    let first = needle_lower[0];
    let first_up = first.to_ascii_uppercase();
    let max_start = haystack.len() - needle_lower.len();
    let mut pos = 0;
    while pos <= max_start {
        let Some(rel) = memchr::memchr2(first, first_up, &haystack[pos..=max_start]) else {
            return false;
        };
        let i = pos + rel;
        if haystack[i + 1..i + needle_lower.len()]
            .iter()
            .zip(&needle_lower[1..])
            .all(|(&h, &n)| h.to_ascii_lowercase() == n)
        {
            return true;
        }
        pos = i + 1;
    }
    false
}

fn contains_utf16le_ci(haystack: &[u8], needle_lower: &[u8]) -> bool {
    let need_bytes = needle_lower.len() * 2;
    if need_bytes == 0 {
        return true;
    }
    if haystack.len() < need_bytes {
        return false;
    }
    let first = needle_lower[0];
    let first_up = first.to_ascii_uppercase();
    let max_start = haystack.len() - need_bytes;
    let mut pos = 0;
    while pos <= max_start {
        let Some(rel) = memchr::memchr2(first, first_up, &haystack[pos..=max_start]) else {
            return false;
        };
        let i = pos + rel;
        if haystack[i + 1] == 0 {
            let mut ok = true;
            for (k, &n) in needle_lower.iter().enumerate().skip(1) {
                if haystack[i + k * 2].to_ascii_lowercase() != n || haystack[i + k * 2 + 1] != 0 {
                    ok = false;
                    break;
                }
            }
            if ok {
                return true;
            }
        }
        pos = i + 1;
    }
    false
}

fn cmd_detect_api(paths: &[String]) -> ExitCode {
    let mut found = HashSet::<&'static str>::new();
    for p in paths {
        let Ok(data) = fs::read(p) else {
            continue;
        };
        for imp in steam_tool_rs::port::parse_pe_import_names(&data) {
            for &(dll, api) in API_DLL_NAMES {
                if imp == dll {
                    found.insert(api);
                }
            }
        }
        if found.contains("dx12") {
            println!("dx12");
            return ExitCode::SUCCESS;
        }
        for &(dll, api) in API_DLL_NAMES {
            if found.contains(api) {
                continue;
            }
            let nb = dll.as_bytes();
            if contains_ascii_ci(&data, nb) || contains_utf16le_ci(&data, nb) {
                found.insert(api);
                if api == "dx12" {
                    println!("dx12");
                    return ExitCode::SUCCESS;
                }
            }
        }
    }
    for api in ["dx12", "dx11", "vulkan", "dx9", "dx8"] {
        if found.contains(api) {
            println!("{api}");
            return ExitCode::SUCCESS;
        }
    }
    println!("unknown");
    ExitCode::SUCCESS
}

fn collect_dualsense_exes(
    top: &Path,
    cur: &Path,
    depth: usize,
    top_files: &mut Vec<PathBuf>,
    deep: &mut Vec<(u64, PathBuf)>,
) {
    let Ok(rd) = fs::read_dir(cur) else {
        return;
    };
    let mut subdirs = Vec::new();
    for entry in rd.flatten() {
        let p = entry.path();
        let is_real_dir = entry
            .file_type()
            .is_ok_and(|ft| !ft.is_symlink() && ft.is_dir());
        if is_real_dir {
            if depth < 3 {
                subdirs.push(p);
            }
            continue;
        }
        let is_exe = p
            .extension()
            .and_then(|e| e.to_str())
            .is_some_and(|e| e.eq_ignore_ascii_case("exe"));
        if !is_exe {
            continue;
        }
        let Ok(meta) = fs::metadata(&p) else {
            continue;
        };
        let sz = meta.len();
        if cur == top {
            top_files.push(p);
        } else if sz > (20u64 << 20) {
            deep.push((sz, p));
        }
    }
    for sub in subdirs {
        collect_dualsense_exes(top, &sub, depth + 1, top_files, deep);
    }
}

fn contains_exact_bytes(haystack: &[u8], needle: &[u8]) -> bool {
    if needle.is_empty() {
        return true;
    }
    if haystack.len() < needle.len() {
        return false;
    }
    let first = needle[0];
    let max_start = haystack.len() - needle.len();
    let mut pos = 0;
    while pos <= max_start {
        let Some(rel) = memchr::memchr(first, &haystack[pos..=max_start]) else {
            return false;
        };
        let i = pos + rel;
        if &haystack[i..i + needle.len()] == needle {
            return true;
        }
        pos = i + 1;
    }
    false
}

fn cmd_dualsense_probe(args: &[String]) -> ExitCode {
    let Some(top_str) = args.first() else {
        return ExitCode::from(1);
    };
    let mut files: Vec<PathBuf> = args
        .iter()
        .skip(1)
        .filter(|s| !s.is_empty())
        .map(PathBuf::from)
        .collect();
    let top = Path::new(top_str);
    let mut deep: Vec<(u64, PathBuf)> = Vec::new();
    collect_dualsense_exes(top, top, 0, &mut files, &mut deep);
    deep.sort_by(|a, b| b.cmp(a));
    for (_, p) in deep.into_iter().take(3) {
        files.push(p);
    }
    const UTF16_DS: &[u8] = b"D\0u\0a\0l\0S\0e\0n\0s\0e\0";
    for p in files {
        let Ok(data) = fs::read(&p) else {
            continue;
        };

        if contains_exact_bytes(&data, b"DualSense") || contains_exact_bytes(&data, UTF16_DS) {
            return ExitCode::SUCCESS;
        }
    }
    ExitCode::from(1)
}

fn read_pe_prefix_or_full(path: &str, prefix_cap: usize) -> Option<Vec<u8>> {
    let f = fs::File::open(path).ok()?;
    let mut buf = Vec::with_capacity(prefix_cap.min(65536));
    f.take(prefix_cap as u64).read_to_end(&mut buf).ok()?;
    if buf.len() >= 0x40 {
        let pe = u32::from_le_bytes([buf[0x3c], buf[0x3d], buf[0x3e], buf[0x3f]]) as usize;
        if pe.saturating_add(512) > buf.len() {
            return fs::read(path).ok();
        }
    }
    Some(buf)
}

fn cmd_mscoree_probe(paths: &[String]) -> ExitCode {
    for p in paths {
        let Ok(data) = fs::read(p) else {
            continue;
        };
        if pe_probes_rs::port::pe_uses_mscoree(data).unwrap_or(false) {
            if let Some(name) = Path::new(p).file_name().and_then(|s| s.to_str()) {
                println!("{name}");
            }
            break;
        }
    }
    ExitCode::SUCCESS
}

fn cmd_malloc_compact_probe(paths: &[String]) -> ExitCode {
    for p in paths {
        let Some(data) = read_pe_prefix_or_full(p, 65536) else {
            continue;
        };
        let mb = pe_probes_rs::port::pe_malloc_compact_mb(data).unwrap_or_default();
        if !mb.is_empty() {
            if let Some(name) = Path::new(p).file_name().and_then(|s| s.to_str()) {
                println!("{name} ({mb})");
            }
            break;
        }
    }
    ExitCode::SUCCESS
}

fn cmd_pe32_probe(args: &[String]) -> ExitCode {
    let Some(p) = args.first() else {
        return ExitCode::from(1);
    };
    let Some(data) = read_pe_prefix_or_full(p, 65536) else {
        return ExitCode::from(1);
    };
    if pe_probes_rs::port::pe_is_32bit(data).unwrap_or(false) {
        ExitCode::SUCCESS
    } else {
        ExitCode::from(1)
    }
}

fn cmd_ags_version(args: &[String]) -> ExitCode {
    let Some(p) = args.first() else {
        return ExitCode::from(1);
    };
    let Ok(data) = fs::read(p) else {
        return ExitCode::from(1);
    };
    let ver = pe_probes_rs::port::ags_version_str(data).unwrap_or_else(|_| "0.0".to_string());
    println!("{ver}");
    ExitCode::SUCCESS
}

fn cmd_write_vi_fonts(args: &[String]) -> ExitCode {
    let Some(out_path) = args.first() else {
        return ExitCode::from(1);
    };
    let Ok(bytes) = pe_probes_rs::port::vi_fonts_reg_bytes() else {
        return ExitCode::from(1);
    };
    if fs::write(out_path, bytes).is_ok() {
        ExitCode::SUCCESS
    } else {
        ExitCode::from(1)
    }
}

fn run_cmd_trim(prog: &str, args: &[&str]) -> String {
    Command::new(prog)
        .args(args)
        .output()
        .ok()
        .filter(|o| o.status.success())
        .and_then(|o| String::from_utf8(o.stdout).ok())
        .map(|s| s.trim().to_string())
        .unwrap_or_default()
}

fn sysctl_str(name: &str) -> String {
    run_cmd_trim("/usr/sbin/sysctl", &["-n", name])
}

fn sysctl_int(name: &str, default: i64) -> i64 {
    sysctl_str(name).parse::<i64>().unwrap_or(default)
}

fn find_ioreg_quoted(out: &str, key: &str) -> String {
    let pat = format!("\"{key}\"");
    let mut rest = out;
    while let Some(pos) = rest.find(&pat) {
        let after_key = rest[pos + pat.len()..].trim_start();
        if let Some(after_eq) = after_key.strip_prefix('=') {
            let after_eq = after_eq.trim_start();
            if let Some(after_q) = after_eq.strip_prefix('"')
                && let Some(end_q) = after_q.find('"')
            {
                return after_q[..end_q].trim().to_string();
            }
        }
        rest = &rest[pos + pat.len()..];
    }
    String::new()
}

fn find_ioreg_uint(out: &str, key: &str) -> i64 {
    let pat = format!("\"{key}\"");
    let mut rest = out;
    while let Some(pos) = rest.find(&pat) {
        let after_key = rest[pos + pat.len()..].trim_start();
        if let Some(after_eq) = after_key.strip_prefix('=') {
            let digits: String = after_eq
                .trim_start()
                .chars()
                .take_while(char::is_ascii_digit)
                .collect();
            if !digits.is_empty()
                && let Ok(n) = digits.parse::<i64>()
            {
                return n;
            }
        }
        rest = &rest[pos + pat.len()..];
    }
    0
}

fn query_agx() -> (String, i64) {
    let out = run_cmd_trim("/usr/sbin/ioreg", &["-rc", "AGXAccelerator"]);
    if out.is_empty() {
        return (String::new(), 0);
    }
    (
        find_ioreg_quoted(&out, "model"),
        find_ioreg_uint(&out, "gpu-core-count"),
    )
}

fn shlex_quote(s: &str) -> String {
    if s.is_empty() {
        return "''".to_string();
    }
    let safe = s.chars().all(|c| {
        c.is_ascii_alphanumeric()
            || matches!(c, '_' | '@' | '%' | '+' | '=' | ':' | ',' | '.' | '/' | '-')
    });
    if safe {
        s.to_string()
    } else {
        format!("'{}'", s.replace('\'', "'\"'\"'"))
    }
}

fn cmd_apple_hw(args: &[String]) -> ExitCode {
    let dump = args.iter().any(|a| a == "--dump");
    let brand_raw = sysctl_str("machdep.cpu.brand_string");
    let brand = if brand_raw.is_empty() {
        "Apple Silicon".to_string()
    } else {
        brand_raw
    };
    let fallback_cpus = std::thread::available_parallelism().map_or(8, |n| n.get() as i64);
    let ncpu = sysctl_int("hw.ncpu", fallback_cpus);
    let p_cores = sysctl_int("hw.perflevel0.physicalcpu", 0);
    let e_cores = sysctl_int("hw.perflevel1.physicalcpu", 0);
    let (mut gpu_model, gpu_cores) = query_agx();

    let (chip, p_mhz, e_mhz, gpu_mhz, family) =
        match steam_tool_rs::port::lookup_chip(Value::String(brand)) {
            Ok(val) => {
                let outer = val.get("$tuple").and_then(Value::as_array);
                let chip_s = outer
                    .and_then(|a| a.first())
                    .and_then(Value::as_str)
                    .unwrap_or("Apple Silicon")
                    .to_string();
                let inner = outer
                    .and_then(|a| a.get(1))
                    .and_then(|v| v.get("$tuple"))
                    .and_then(Value::as_array);
                let p = inner
                    .and_then(|a| a.first())
                    .and_then(Value::as_i64)
                    .unwrap_or(3500);
                let e = inner
                    .and_then(|a| a.get(1))
                    .and_then(Value::as_i64)
                    .unwrap_or(2400);
                let g = inner
                    .and_then(|a| a.get(2))
                    .and_then(Value::as_i64)
                    .unwrap_or(1400);
                let f = inner
                    .and_then(|a| a.get(3))
                    .and_then(Value::as_str)
                    .unwrap_or("Apple")
                    .to_string();
                (chip_s, p, e, g, f)
            }
            Err(_) => (
                "Apple Silicon".to_string(),
                3500,
                2400,
                1400,
                "Apple".to_string(),
            ),
        };

    if gpu_model.is_empty() {
        gpu_model.clone_from(&chip);
    }
    let gpu_name = if gpu_cores > 0 {
        format!("{gpu_model} ({gpu_cores}-Core GPU)")
    } else {
        gpu_model
    };
    let ghz = (p_mhz as f64) / 1000.0;
    let cpu_name = if p_cores > 0 && e_cores > 0 {
        format!("{chip} {ncpu}-Core ({p_cores}P+{e_cores}E) @ {ghz:.2}GHz")
    } else {
        format!("{chip} {ncpu}-Core @ {ghz:.2}GHz")
    };

    let pairs = [
        ("APPLE_CHIP", chip),
        ("APPLE_FAMILY", family),
        ("APPLE_GPU_NAME", gpu_name),
        ("APPLE_GPU_CORES", gpu_cores.to_string()),
        ("APPLE_GPU_MHZ", gpu_mhz.to_string()),
        ("APPLE_CPU_NAME", cpu_name),
        ("APPLE_CPU_MHZ", p_mhz.to_string()),
        ("APPLE_CPU_ECORE_MHZ", e_mhz.to_string()),
        ("APPLE_CPU_THREADS", ncpu.to_string()),
        ("APPLE_CPU_PCORES", p_cores.to_string()),
        ("APPLE_CPU_ECORES", e_cores.to_string()),
    ];
    for (k, v) in pairs {
        if dump {
            println!("{k}={v}");
        } else {
            println!("{k}={}", shlex_quote(&v));
        }
    }
    ExitCode::SUCCESS
}

fn cmd_cache_gc(args: &[String]) -> ExitCode {
    let mut max_gb = 4.0_f64;
    let mut max_age_days = 45.0_f64;
    let mut dry_run = false;
    let mut json_out = false;
    let mut quiet = false;

    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--dry-run" => dry_run = true,
            "--json" => json_out = true,
            "--quiet" => quiet = true,
            "--max-gb" => {
                i += 1;
                let Some(v) = args.get(i).and_then(|s| s.parse::<f64>().ok()) else {
                    eprintln!("error: invalid --max-gb value");
                    return ExitCode::from(2);
                };
                max_gb = v;
            }
            "--max-age-days" => {
                i += 1;
                let Some(v) = args.get(i).and_then(|s| s.parse::<f64>().ok()) else {
                    eprintln!("error: invalid --max-age-days value");
                    return ExitCode::from(2);
                };
                max_age_days = v;
            }
            other if other.starts_with("--max-gb=") => {
                let Some(v) = other
                    .strip_prefix("--max-gb=")
                    .and_then(|s| s.parse::<f64>().ok())
                else {
                    return ExitCode::from(2);
                };
                max_gb = v;
            }
            other if other.starts_with("--max-age-days=") => {
                let Some(v) = other
                    .strip_prefix("--max-age-days=")
                    .and_then(|s| s.parse::<f64>().ok())
                else {
                    return ExitCode::from(2);
                };
                max_age_days = v;
            }
            _ => {}
        }
        i += 1;
    }

    let home = env::var_os("HOME").map_or_else(|| PathBuf::from("/"), PathBuf::from);
    let buckets = [
        ("d3d12_msc", home.join("Library/Caches/d3d12mtl/msc")),
        (
            "d3d12_archives",
            home.join("Library/Caches/d3d12mtl/archives"),
        ),
        ("vk_cache", home.join("Library/Caches/tessera-vk")),
        ("d3d12_misc", home.join("Library/Caches/d3d12mtl")),
    ];

    let os_build = run_cmd_trim("sysctl", &["-n", "kern.osversion"]);
    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_or(0.0, |d| d.as_secs_f64());
    let age_cutoff = now - max_age_days.max(1.0) * 86400.0;
    let max_bytes = (max_gb.max(0.25) * (1024.0_f64 * 1024.0 * 1024.0)) as i64;

    let mut seen = HashSet::<PathBuf>::new();
    let mut all_files: Vec<(f64, i64, PathBuf, &'static str)> = Vec::new();
    let mut bucket_bytes = Map::<String, Value>::new();

    for (name, root) in &buckets {
        let mut total = 0i64;
        if let Ok(entries) = cache_gc_rs::port::scan_files(root.clone()) {
            for item in entries {
                let Some(tup) = item.get("$tuple").and_then(Value::as_array) else {
                    continue;
                };
                let ts = tup.first().and_then(Value::as_f64).unwrap_or(0.0);
                let sz = tup.get(1).and_then(Value::as_i64).unwrap_or(0);
                let Some(p_str) = tup
                    .get(2)
                    .and_then(|v| v.get("$path"))
                    .and_then(Value::as_str)
                else {
                    continue;
                };
                let p = PathBuf::from(p_str);
                let rp = fs::canonicalize(&p).unwrap_or_else(|_| p.clone());
                if !seen.insert(rp) {
                    continue;
                }
                all_files.push((ts, sz, p, name));
                total += sz;
            }
        }
        bucket_bytes.insert((*name).to_string(), json!(total));
    }

    let total_before_bytes: i64 = bucket_bytes.values().filter_map(Value::as_i64).sum();
    let mut removed_files = 0i64;
    let mut removed_bytes = 0i64;
    let mut stale_dirs_removed = 0i64;
    let mut kept: Vec<(f64, i64, PathBuf, &'static str)> = Vec::new();

    for (ts, sz, p, bucket) in all_files {
        let fname = p.file_name().and_then(|s| s.to_str()).unwrap_or("");
        let is_mtlar = Path::new(fname)
            .extension()
            .is_some_and(|ext| ext == "mtlar");
        let stale_os = bucket == "d3d12_archives"
            && is_mtlar
            && !os_build.is_empty()
            && !fname.contains(&format!("_{os_build}.mtlar"))
            && (now - ts) > 3600.0;
        let expired = ts < age_cutoff;
        if stale_os || expired {
            if !dry_run && fs::remove_file(&p).is_err() {
                kept.push((ts, sz, p, bucket));
                continue;
            }
            removed_files += 1;
            removed_bytes += sz;
        } else {
            kept.push((ts, sz, p, bucket));
        }
    }

    kept.sort_by(|a, b| a.0.total_cmp(&b.0));
    let mut remaining_bytes: i64 = kept.iter().map(|x| x.1).sum();
    for (_, sz, p, _) in &kept {
        if remaining_bytes <= max_bytes {
            break;
        }
        if !dry_run && fs::remove_file(p).is_err() {
            continue;
        }
        remaining_bytes -= *sz;
        removed_files += 1;
        removed_bytes += *sz;
    }

    let darwin_cache = run_cmd_trim("getconf", &["DARWIN_USER_CACHE_DIR"]);
    if !darwin_cache.is_empty() {
        let metal_dir = PathBuf::from(darwin_cache).join("com.apple.metal");
        if let Ok(rd) = fs::read_dir(metal_dir) {
            for entry in rd.flatten() {
                let p = entry.path();
                let name = entry.file_name();
                if name.to_str().is_some_and(|s| s.starts_with("gpuarchiver-"))
                    && p.is_dir()
                    && let Ok(meta) = fs::metadata(&p)
                    && let Ok(mod_t) = meta.modified()
                    && let Ok(dur) = mod_t.duration_since(UNIX_EPOCH)
                    && (now - dur.as_secs_f64()) > 3600.0
                {
                    if !dry_run {
                        let _ = fs::remove_dir_all(&p);
                    }
                    stale_dirs_removed += 1;
                }
            }
        }
    }

    if json_out {
        let mut summary = Map::new();
        summary.insert("os_build".to_string(), json!(os_build));
        summary.insert("dry_run".to_string(), json!(dry_run));
        summary.insert("budget_gb".to_string(), json!(max_gb));
        summary.insert(
            "buckets_before_bytes".to_string(),
            Value::Object(bucket_bytes),
        );
        summary.insert("total_before_bytes".to_string(), json!(total_before_bytes));
        summary.insert("removed_files".to_string(), json!(removed_files));
        summary.insert("removed_bytes".to_string(), json!(removed_bytes));
        summary.insert(
            "stale_gpuarchiver_dirs".to_string(),
            json!(stale_dirs_removed),
        );
        summary.insert("remaining_bytes".to_string(), json!(remaining_bytes));
        if let Ok(s) = serde_json::to_string_pretty(&Value::Object(summary)) {
            println!("{s}");
        }
    } else if !quiet {
        let mode = if dry_run { "DRY-RUN" } else { "CLEANED" };
        println!("[tessera cache_gc] ({mode}, OS {os_build}, budget {max_gb:.1} GB)");
        for (k, v) in &bucket_bytes {
            let b = v.as_i64().unwrap_or(0);
            if b > 0 {
                let fmt = cache_gc_rs::port::format_mb(b).unwrap_or_default();
                println!("  {k:16}: {fmt}");
            }
        }
        let fmt_tot = cache_gc_rs::port::format_mb(total_before_bytes).unwrap_or_default();
        let fmt_rec = cache_gc_rs::port::format_mb(removed_bytes).unwrap_or_default();
        let fmt_rem = cache_gc_rs::port::format_mb(remaining_bytes).unwrap_or_default();
        println!("  Total before    : {fmt_tot}");
        println!(
            "  Reclaimed       : {fmt_rec} ({removed_files} files, {stale_dirs_removed} stale gpuarchiver dirs)"
        );
        println!("  Remaining       : {fmt_rem}");
    }
    ExitCode::SUCCESS
}

fn posix_pathconf(path: &Path, name: libc::c_int) -> Result<i64, String> {
    let cpath = CString::new(path.as_os_str().as_bytes()).map_err(|e| e.to_string())?;

    let val = unsafe { libc::pathconf(cpath.as_ptr(), name) };
    if val < 0 {
        Err(std::io::Error::last_os_error().to_string())
    } else {
        Ok(val)
    }
}

fn format_dec_even(val: f64, decimals: u32) -> String {
    let scale = 10u128.pow(decimals);
    let negative = val.is_sign_negative();
    let bits = val.to_bits();
    let exp_bits = ((bits >> 52) & 0x7ff) as i32;
    let mant_bits = bits & ((1u64 << 52) - 1);
    if exp_bits == 0 && mant_bits == 0 {
        let sign = if negative { "-" } else { "" };
        if decimals == 0 {
            return format!("{sign}0");
        }
        return format!("{sign}0.{:0width$}", 0, width = decimals as usize);
    }
    let (sig, exp2) = if exp_bits == 0 {
        (mant_bits, -1074i32)
    } else {
        (mant_bits | (1u64 << 52), exp_bits - 1075)
    };
    let num = u128::from(sig) * scale;
    let scaled = if exp2 >= 0 {
        num << (exp2 as u32)
    } else {
        let shift = (-exp2) as u32;
        if shift >= 128 {
            0u128
        } else {
            let q = num >> shift;
            let rem = num & ((1u128 << shift) - 1);
            let half = 1u128 << (shift - 1);
            if rem > half || (rem == half && (q & 1) == 1) {
                q + 1
            } else {
                q
            }
        }
    };
    let sign = if negative { "-" } else { "" };
    if decimals == 0 {
        format!("{sign}{scaled}")
    } else {
        format!(
            "{sign}{}.{:0width$}",
            scaled / scale,
            scaled % scale,
            width = decimals as usize
        )
    }
}

fn cmd_doctor(args: &[String]) -> ExitCode {
    let json_out = args.iter().any(|a| a == "--json");
    let home = env::var_os("HOME").map_or_else(|| PathBuf::from("/"), PathBuf::from);
    let protium_root = env::var_os("D3D12METAL_ROOT")
        .map_or_else(|| home.join("projects/protium-release"), PathBuf::from);

    struct Check {
        name: &'static str,
        status: &'static str,
        detail: String,
        fix: String,
    }
    let mut checks: Vec<Check> = Vec::with_capacity(10);
    let mut add = |name: &'static str, status: &'static str, detail: String, fix: &str| {
        checks.push(Check {
            name,
            status,
            detail,
            fix: fix.to_string(),
        });
    };

    let macos_ver = run_cmd_trim("sw_vers", &["-productVersion"]);
    let os_build = run_cmd_trim("sysctl", &["-n", "kern.osversion"]);
    let cpu_brand = run_cmd_trim("sysctl", &["-n", "machdep.cpu.brand_string"]);
    let mem_bytes = run_cmd_trim("sysctl", &["-n", "hw.memsize"])
        .parse::<i64>()
        .unwrap_or(0);
    let mem_gb = (mem_bytes as f64) / (1024.0 * 1024.0 * 1024.0);
    let major = macos_ver
        .split('.')
        .next()
        .and_then(|s| s.parse::<i32>().ok())
        .unwrap_or(0);
    if major >= 26 {
        add(
            "macOS & Apple Silicon",
            "OK",
            format!(
                "macOS {macos_ver} ({os_build}), {cpu_brand}, {} GB UMA",
                format_dec_even(mem_gb, 0)
            ),
            "",
        );
    } else {
        add(
            "macOS & Apple Silicon",
            "FAIL",
            format!("macOS {macos_ver} ({os_build}) — Metal 4 requires macOS 26+"),
            "Upgrade to macOS 26+ (Tahoe/27.x) for Metal 4.",
        );
    }

    let msc_path = env::var_os("D3D12MTL_MSC_PATH").map_or_else(
        || PathBuf::from("/usr/local/lib/libmetalirconverter.dylib"),
        PathBuf::from,
    );
    if let Ok(meta) = fs::metadata(&msc_path) {
        add(
            "Metal Shader Converter",
            "OK",
            format!("Found {} ({} KB)", msc_path.display(), meta.len() / 1024),
            "",
        );
    } else {
        add(
            "Metal Shader Converter",
            "FAIL",
            format!("Missing {}", msc_path.display()),
            "Install Apple Metal Shader Converter (libmetalirconverter.dylib) into /usr/local/lib.",
        );
    }

    let rt_dx12 = protium_root.join("runtime-d3d12mtl");
    let rt_stock = protium_root.join("runtime-stock");
    let required = [
        (
            "D3D12 Unix backend",
            rt_dx12.join("lib/wine/aarch64-unix/d3d12.so"),
        ),
        (
            "D3D12 PE DLL",
            rt_dx12.join("lib/wine/aarch64-windows/d3d12.dll"),
        ),
        (
            "D3D12Core Agility 619",
            rt_dx12.join("lib/wine/aarch64-windows/d3d12core.dll"),
        ),
        (
            "DXGI PE DLL",
            rt_dx12.join("lib/wine/aarch64-windows/dxgi.dll"),
        ),
        (
            "NGX MetalFX",
            rt_dx12.join("lib/wine/ngx_metalfx/nvngx.dll"),
        ),
        ("NVAPI64", rt_dx12.join("lib/wine/nvapi/nvapi64.dll")),
        (
            "D3D11 Metal 4 winemetal",
            rt_stock.join("lib/wine/aarch64-unix/winemetal.so"),
        ),
        (
            "Vulkan Metal 4 layer",
            rt_stock.join("lib/external/libtessera_vk.dylib"),
        ),
    ];
    let missing: Vec<&str> = required
        .iter()
        .filter(|(_, p)| !p.exists())
        .map(|(l, _)| *l)
        .collect();
    if missing.is_empty() {
        add(
            "Tessera Runtime Binaries",
            "OK",
            format!(
                "All {} core binaries installed in {}",
                required.len(),
                protium_root.display()
            ),
            "",
        );
    } else {
        add(
            "Tessera Runtime Binaries",
            "WARN",
            format!("Missing: {}", missing.join(", ")),
            "Run `make -f x64.mk test` and `make -f d3d11.mk install` / `make -f vulkan.mk install`.",
        );
    }

    let steam_base = home.join("Library/Application Support/Steam/compatibilitytools.d");
    let steam_tool_dirs = [
        steam_base.join("tessera-macos/run"),
        steam_base.join("d3d12-metal/run"),
        steam_base.join("d3d12-metal-dx11/run"),
    ];
    let present_count = steam_tool_dirs.iter().filter(|p| p.exists()).count();
    if present_count == steam_tool_dirs.len() {
        add(
            "Steam Tool Sync",
            "OK",
            format!("Installed in all {present_count} Steam tool folders"),
            "",
        );
    } else if present_count > 0 {
        add(
            "Steam Tool Sync",
            "WARN",
            format!("Found in {present_count}/{} folders", steam_tool_dirs.len()),
            "Run `tools/install_steam_tool.sh` to sync all folders.",
        );
    } else {
        add(
            "Steam Tool Sync",
            "WARN",
            "Steam tool not installed in compatibilitytools.d".to_string(),
            "Run `tools/install_steam_tool.sh`.",
        );
    }

    let notproton = home.join("Library/Application Support/NotProton/notproton.dylib");
    if notproton.exists() {
        add(
            "NotProton Steam Hook",
            "OK",
            format!("Present ({})", notproton.display()),
            "",
        );
    } else {
        add(
            "NotProton Steam Hook",
            "INFO",
            "NotProton not found (optional unless launching via Steam macOS UI)".to_string(),
            "",
        );
    }

    let steam_common = home.join("Library/Application Support/Steam/steamapps/common");
    let probe_dir = if steam_common.exists() {
        &steam_common
    } else {
        &home
    };
    match (
        posix_pathconf(probe_dir, 11),
        posix_pathconf(probe_dir, libc::_PC_PATH_MAX),
    ) {
        (Ok(case_sens), Ok(path_max)) => {
            if case_sens == 1 {
                add(
                    "APFS Volume Check",
                    "WARN",
                    format!(
                        "{} is CASE-SENSITIVE (PATH_MAX={path_max}) — some Windows games fail asset lookup",
                        probe_dir.display()
                    ),
                    "Use a case-insensitive APFS volume for Steam libraries when possible.",
                );
            } else {
                add(
                    "APFS Volume Check",
                    "OK",
                    format!(
                        "{} is case-insensitive APFS (PATH_MAX={path_max})",
                        probe_dir.display()
                    ),
                    "",
                );
            }
        }
        (Err(e), _) | (_, Err(e)) => {
            add(
                "APFS Volume Check",
                "INFO",
                format!("pathconf unavailable ({e})"),
                "",
            );
        }
    }

    let d3d12_cache =
        doctor_rs::port::dir_size_bytes(home.join("Library/Caches/d3d12mtl")).unwrap_or(0);
    let vk_cache =
        doctor_rs::port::dir_size_bytes(home.join("Library/Caches/tessera-vk")).unwrap_or(0);
    let total_gb = ((d3d12_cache + vk_cache) as f64) / (1024.0 * 1024.0 * 1024.0);
    let cache_status = if total_gb > 6.0 { "WARN" } else { "OK" };
    add(
        "Shader & PSO Caches",
        cache_status,
        format!(
            "D3D12={} MB, Vulkan={} MB (total {} GB)",
            format_dec_even((d3d12_cache as f64) / 1_048_576.0, 1),
            format_dec_even((vk_cache as f64) / 1_048_576.0, 1),
            format_dec_even(total_gb, 2),
        ),
        if cache_status == "WARN" {
            "Run `python3 tools/cache_gc.py --max-gb 4` to reclaim old entries."
        } else {
            ""
        },
    );

    let darwin_cache = run_cmd_trim("getconf", &["DARWIN_USER_CACHE_DIR"]);
    if !darwin_cache.is_empty() {
        let db = PathBuf::from(darwin_cache).join("com.apple.metal/archiveUsage.db");
        if let Ok(meta) = fs::metadata(&db) {
            let db_kb = (meta.len() as f64) / 1024.0;
            if db_kb >= 768.0 {
                add(
                    "Metal archiveUsage.db",
                    "WARN",
                    format!(
                        "{} KB (>= 768 KB Mullion corruption risk!)",
                        format_dec_even(db_kb, 0)
                    ),
                    "Tessera auto-cleans this on next launch; or remove it manually.",
                );
            } else {
                add(
                    "Metal archiveUsage.db",
                    "OK",
                    format!("{} KB (healthy)", format_dec_even(db_kb, 0)),
                    "",
                );
            }
        } else {
            add(
                "Metal archiveUsage.db",
                "OK",
                "Clean (not yet created)".to_string(),
                "",
            );
        }
    }

    let batt_txt = run_cmd_trim("pmset", &["-g", "batt"]);
    if !batt_txt.is_empty() {
        let mut lines = batt_txt.lines();
        let first = lines.next().unwrap_or("");
        let second = lines.next().map_or("", str::trim);
        add("Power & Battery", "OK", format!("{first} | {second}"), "");
    } else {
        add(
            "Power & Battery",
            "INFO",
            "pmset output unavailable".to_string(),
            "",
        );
    }

    let audio_txt = run_cmd_trim("system_profiler", &["SPAudioDataType"]);
    let bt_warn =
        audio_txt.contains("Bluetooth") && audio_txt.contains("Default Input Device: Yes");
    if bt_warn {
        add(
            "Audio & Bluetooth HFP",
            "WARN",
            "Bluetooth headset appears as default input device (can drop output to 16 kHz SCO mono in games)"
                .to_string(),
            "Set Built-in Microphone as macOS default input or launch with `-dxm-no-bt-hfp`.",
        );
    } else {
        add(
            "Audio & Bluetooth HFP",
            "OK",
            "No Bluetooth HFP mic hijack detected".to_string(),
            "",
        );
    }

    let wineserver = rt_dx12.join("bin/wineserver");
    let ntdll_so = rt_dx12.join("lib/wine/aarch64-unix/ntdll.so");
    if wineserver.exists() && ntdll_so.exists() {
        let has_dxmsync = fs::read(&ntdll_so)
            .map(|b| contains_ascii_ci(&b, b"dxmsync"))
            .unwrap_or(false);
        add(
            "DXMsync & Wine Runtime",
            if has_dxmsync { "OK" } else { "WARN" },
            format!(
                "ntdll.so DXMsync={} ({})",
                if has_dxmsync {
                    "enabled"
                } else {
                    "not detected"
                },
                rt_dx12.display()
            ),
            "",
        );
    } else {
        add(
            "DXMsync & Wine Runtime",
            "WARN",
            format!("Incomplete Wine runtime at {}", rt_dx12.display()),
            "",
        );
    }

    if json_out {
        let arr: Vec<Value> = checks
            .iter()
            .map(|c| {
                let mut m = Map::new();
                m.insert("name".to_string(), json!(c.name));
                m.insert("status".to_string(), json!(c.status));
                m.insert("detail".to_string(), json!(c.detail));
                m.insert("fix".to_string(), json!(c.fix));
                Value::Object(m)
            })
            .collect();
        let mut root = Map::new();
        root.insert("checks".to_string(), Value::Array(arr));
        if let Ok(s) = serde_json::to_string_pretty(&Value::Object(root)) {
            println!("{s}");
        }
        return if checks.iter().all(|c| c.status != "FAIL") {
            ExitCode::SUCCESS
        } else {
            ExitCode::from(1)
        };
    }

    let use_color = std::io::stdout().is_terminal();
    let color_for = |st: &str| -> &'static str {
        match st {
            "OK" => "\x1b[32m",
            "WARN" => "\x1b[33m",
            "FAIL" => "\x1b[31m",
            "INFO" => "\x1b[36m",
            _ => "",
        }
    };
    println!("=== Tessera Doctor ===");
    let mut fails = 0usize;
    let mut warns = 0usize;
    for c in &checks {
        if c.status == "FAIL" {
            fails += 1;
        } else if c.status == "WARN" {
            warns += 1;
        }
        let badge = if use_color {
            format!("{}[{:<4}]\x1b[0m", color_for(c.status), c.status)
        } else {
            format!("[{:<4}]", c.status)
        };
        println!("  {badge} {:24} : {}", c.name, c.detail);
        if !c.fix.is_empty() {
            println!("         -> Fix: {}", c.fix);
        }
    }
    println!(
        "Summary: {} checks ({fails} fail, {warns} warn)",
        checks.len()
    );
    if fails > 0 {
        ExitCode::from(1)
    } else {
        ExitCode::SUCCESS
    }
}

fn main() -> ExitCode {
    let args: Vec<String> = env::args().skip(1).collect();
    let Some((sub, rest)) = args.split_first() else {
        eprintln!(
            "usage: tessera-tools <detect-api|apple-hw|cache-gc|doctor|dualsense-probe|mscoree-probe|malloc-compact-probe|pe32-probe|ags-version|write-vi-fonts> [args...]"
        );
        return ExitCode::from(2);
    };
    match sub.as_str() {
        "detect-api" => cmd_detect_api(rest),
        "apple-hw" => cmd_apple_hw(rest),
        "cache-gc" => cmd_cache_gc(rest),
        "doctor" => cmd_doctor(rest),
        "dualsense-probe" => cmd_dualsense_probe(rest),
        "mscoree-probe" => cmd_mscoree_probe(rest),
        "malloc-compact-probe" => cmd_malloc_compact_probe(rest),
        "pe32-probe" => cmd_pe32_probe(rest),
        "ags-version" => cmd_ags_version(rest),
        "write-vi-fonts" => cmd_write_vi_fonts(rest),
        other => {
            eprintln!("error: unknown subcommand `{other}`");
            ExitCode::from(2)
        }
    }
}
