#![forbid(unsafe_code)]

use std::collections::{HashMap, HashSet};
use std::ffi::c_int;

fn read_u32_le(slice: &[u8], off: usize) -> Option<u32> {
    let bytes: [u8; 4] = slice.get(off..off.checked_add(4)?)?.try_into().ok()?;
    Some(u32::from_le_bytes(bytes))
}

fn read_u64_le(slice: &[u8], off: usize) -> Option<u64> {
    let bytes: [u8; 8] = slice.get(off..off.checked_add(8)?)?.try_into().ok()?;
    Some(u64::from_le_bytes(bytes))
}

fn find_subslice(hay: &[u8], needle: &[u8]) -> Option<usize> {
    if needle.is_empty() {
        return Some(0);
    }
    hay.windows(needle.len()).position(|w| w == needle)
}

fn contains_subslice(hay: &[u8], needle: &[u8]) -> bool {
    find_subslice(hay, needle).is_some()
}

fn write_out(src: &[u8], out: &mut [u8], written: Option<&mut usize>) {
    if let Some(w) = written {
        *w = src.len();
    }
    if !out.is_empty() && !src.is_empty() {
        let cp = src.len().min(out.len());
        out[..cp].copy_from_slice(&src[..cp]);
    }
}

fn split_lines_exact(s: &[u8]) -> Vec<&[u8]> {
    s.split(|&b| b == b'\n').collect()
}

pub fn dxil_seam_uses_cull_distance(code: &[u8]) -> c_int {
    const NAME: &[u8] = b"sv_culldistance";
    if code.len() < NAME.len() {
        return 0;
    }
    for win in code.windows(NAME.len()) {
        if (win[0] | 0x20) == b's'
            && win
                .iter()
                .zip(NAME.iter())
                .all(|(&c, &n)| c != 0 && c.to_ascii_lowercase() == n)
        {
            return 1;
        }
    }
    0
}

pub fn dxil_seam_uses_i64_atomics(code: &[u8]) -> c_int {
    if code.len() < 32 || &code[..4] != b"DXBC" {
        return 0;
    }
    let Some(n) = read_u32_le(code, 28) else {
        return 0;
    };
    let mask: u64 = 0x40_0000 | 0x80_0000 | 0x1000_0000;
    for i in 0..n {
        let Some(entry_off) = 32usize.checked_add((i as usize).saturating_mul(4)) else {
            break;
        };
        if entry_off.saturating_add(4) > code.len() {
            break;
        }
        let Some(off_u32) = read_u32_le(code, entry_off) else {
            break;
        };
        let off = off_u32 as usize;
        let Some(end16) = off.checked_add(16) else {
            continue;
        };
        if end16 > code.len() || code.get(off..off + 4) != Some(b"SFI0".as_slice()) {
            continue;
        }
        let Some(flags) = read_u64_le(code, off + 8) else {
            return 0;
        };
        return c_int::from((flags & mask) != 0);
    }
    0
}

pub fn dxil_seam_uses_tex_uav(code: &[u8]) -> c_int {
    if code.len() < 32 || &code[..4] != b"DXBC" {
        return 0;
    }
    let Some(n) = read_u32_le(code, 28) else {
        return 0;
    };
    for i in 0..n {
        let Some(entry_off) = 32usize.checked_add((i as usize).saturating_mul(4)) else {
            break;
        };
        if entry_off.saturating_add(4) > code.len() {
            break;
        }
        let Some(off_u32) = read_u32_le(code, entry_off) else {
            break;
        };
        let off = off_u32 as usize;
        let Some(hdr_end) = off.checked_add(8) else {
            continue;
        };
        if hdr_end > code.len() {
            continue;
        }
        let Some(psize_u32) = read_u32_le(code, off + 4) else {
            continue;
        };
        let Some(chunk_end) = hdr_end.checked_add(psize_u32 as usize) else {
            continue;
        };
        if code.get(off..off + 4) != Some(b"PSV0".as_slice()) || chunk_end > code.len() {
            continue;
        }
        let mut pos = hdr_end;
        let end = chunk_end;
        if end.saturating_sub(pos) < 4 {
            return 0;
        }
        let Some(info_u32) = read_u32_le(code, pos) else {
            return 0;
        };
        let info = info_u32 as usize;
        if info > (end - pos) - 4 {
            return 0;
        }
        pos += 4 + info;
        if end.saturating_sub(pos) < 4 {
            return 0;
        }
        let Some(count) = read_u32_le(code, pos) else {
            return 0;
        };
        pos += 4;
        if count == 0 || end.saturating_sub(pos) < 4 {
            return 0;
        }
        let Some(rec_u32) = read_u32_le(code, pos) else {
            return 0;
        };
        pos += 4;
        let rec = rec_u32 as usize;
        if rec < 4 {
            return 0;
        }
        for _ in 0..count {
            if rec > end.saturating_sub(pos) {
                break;
            }
            let Some(ty) = read_u32_le(code, pos) else {
                break;
            };
            let kind = if rec >= 24 {
                read_u32_le(code, pos + 16).unwrap_or(0)
            } else {
                0
            };
            let hit = if rec >= 24 {
                ty == 6 && (kind == 2 || kind == 7)
            } else {
                ty == 6
            };
            if hit {
                return 1;
            }
            pos += rec;
        }
        return 0;
    }
    0
}

pub fn dxil_seam_uses_typed_buffers(code: &[u8]) -> c_int {
    if code.len() < 32 || &code[..4] != b"DXBC" {
        return 0;
    }
    let Some(n) = read_u32_le(code, 28) else {
        return 0;
    };
    let mut has_dxil = false;
    for i in 0..n {
        let Some(entry_off) = 32usize.checked_add((i as usize).saturating_mul(4)) else {
            break;
        };
        if entry_off.saturating_add(4) > code.len() {
            break;
        }
        let Some(off_u32) = read_u32_le(code, entry_off) else {
            break;
        };
        let off = off_u32 as usize;
        let Some(hdr_end) = off.checked_add(8) else {
            continue;
        };
        if hdr_end > code.len() {
            continue;
        }
        let Some(psize_u32) = read_u32_le(code, off + 4) else {
            continue;
        };
        if code.get(off..off + 4) == Some(b"DXIL".as_slice()) {
            has_dxil = true;
        }
        let Some(chunk_end) = hdr_end.checked_add(psize_u32 as usize) else {
            continue;
        };
        if code.get(off..off + 4) != Some(b"PSV0".as_slice()) || chunk_end > code.len() {
            continue;
        }
        let mut pos = hdr_end;
        let end = chunk_end;
        if end.saturating_sub(pos) < 4 {
            return 1;
        }
        let Some(info_u32) = read_u32_le(code, pos) else {
            return 1;
        };
        let info = info_u32 as usize;
        if info > (end - pos) - 4 {
            return 1;
        }
        pos += 4 + info;
        if end.saturating_sub(pos) < 4 {
            return 1;
        }
        let Some(count) = read_u32_le(code, pos) else {
            return 1;
        };
        pos += 4;
        if count == 0 {
            return 0;
        }
        if end.saturating_sub(pos) < 4 {
            return 1;
        }
        let Some(rec_u32) = read_u32_le(code, pos) else {
            return 1;
        };
        pos += 4;
        let rec = rec_u32 as usize;
        if rec < 4 {
            return 1;
        }
        for _ in 0..count {
            if rec > end.saturating_sub(pos) {
                break;
            }
            let Some(ty) = read_u32_le(code, pos) else {
                break;
            };
            let kind = if rec >= 24 {
                read_u32_le(code, pos + 16).unwrap_or(0)
            } else {
                0
            };
            let hit = if rec >= 24 {
                kind == 10
            } else {
                ty == 3 || ty == 6
            };
            if hit {
                return 1;
            }
            pos += rec;
        }
        return 0;
    }
    c_int::from(!has_dxil)
}

fn parse_u32_prefix(s: &[u8]) -> Option<(u32, usize)> {
    let mut i = 0usize;
    let mut v = 0u64;
    while i < s.len() && s[i].is_ascii_digit() {
        v = v.saturating_mul(10).saturating_add((s[i] - b'0') as u64);
        i += 1;
    }
    if i == 0 || v > u32::MAX as u64 {
        return None;
    }
    Some((v as u32, i))
}

fn rewrite_cull_vec(ir: &[u8]) -> (c_int, Option<Vec<u8>>) {
    const PAT: &[u8] = b"!\"sv_culldistance\", i8 ";
    const CLIP_PAT: &[u8] = b"!\"sv_clipdistance\", i8 ";
    if ir.len() < 31 || dxil_seam_uses_cull_distance(ir) == 0 {
        return (0, None);
    }
    let low: Vec<u8> = ir.iter().map(|b| b.to_ascii_lowercase()).collect();
    let mut work: Vec<u8> = ir.to_vec();
    let mut n: c_int = 0;

    let mut max_md_id = 0u32;
    let mut md_i32_lists: std::collections::HashMap<u32, Vec<u32>> = std::collections::HashMap::new();
    for line in ir.split(|&b| b == b'\n') {
        if !line.starts_with(b"!") {
            continue;
        }
        let Some((id, dlen)) = parse_u32_prefix(&line[1..]) else {
            continue;
        };
        if id > max_md_id {
            max_md_id = id;
        }
        let rest = &line[1 + dlen..];
        let trimmed = rest.trim_ascii_start();
        if let Some(after_eq) = trimmed.strip_prefix(b"=") {
            let body = after_eq.trim_ascii_start();
            if let Some(inner) = body.strip_prefix(b"!{")
                && let Some(end) = inner.iter().position(|&b| b == b'}')
            {
                let mut vals = Vec::new();
                let mut ok = true;
                for part in inner[..end].split(|&b| b == b',') {
                    let p = part.trim_ascii();
                    if let Some(num) = p.strip_prefix(b"i32 ")
                        && let Some((v, nl)) = parse_u32_prefix(num.trim_ascii_start())
                        && nl == num.trim_ascii().len()
                    {
                        vals.push(v);
                    } else {
                        ok = false;
                        break;
                    }
                }
                if ok && !vals.is_empty() {
                    md_i32_lists.insert(id, vals);
                }
            }
        }
    }

    let mut used_clip_idx: std::collections::HashSet<u32> = std::collections::HashSet::new();
    let mut cat = 0usize;
    while cat + CLIP_PAT.len() <= ir.len() {
        let Some(rel) = find_subslice(&low[cat..], CLIP_PAT) else {
            break;
        };
        cat += rel;
        if cat + 31 <= ir.len()
            && let Some(krel) = find_subslice(&low[cat + 24..], b", i8 6,")
        {
            let kind = cat + 24 + krel;
            if kind <= cat + 32 {
                let after = &ir[kind + 7..];
                let ws = after.iter().take_while(|&&b| b == b' ').count();
                if after.get(ws) == Some(&b'!')
                    && let Some((mid, _)) = parse_u32_prefix(&after[ws + 1..])
                    && let Some(vals) = md_i32_lists.get(&mid)
                {
                    for &v in vals {
                        used_clip_idx.insert(v);
                    }
                }
            }
        }
        cat += 18;
    }

    let mut ref_replacements: Vec<(usize, usize, String)> = Vec::new();
    let mut appended_mds: Vec<String> = Vec::new();
    let mut at = 0usize;
    while at + PAT.len() <= ir.len() {
        let Some(rel) = find_subslice(&low[at..], PAT) else {
            break;
        };
        at += rel;
        if at + 31 <= ir.len()
            && let Some(krel) = find_subslice(&low[at + 24..], b", i8 7,")
        {
            let kind = at + 24 + krel;
            if kind <= at + 32 {
                work[kind..kind + 7].copy_from_slice(b", i8 6,");
                work[at..at + 18].copy_from_slice(b"!\"SV_ClipDistance\"");
                n += 1;
                if !used_clip_idx.is_empty() {
                    let after_pos = kind + 7;
                    let after = &ir[after_pos..];
                    let ws = after.iter().take_while(|&&b| b == b' ').count();
                    if after.get(ws) == Some(&b'!')
                        && let Some((mid, dlen)) = parse_u32_prefix(&after[ws + 1..])
                        && let Some(vals) = md_i32_lists.get(&mid)
                    {
                        let collides = vals.iter().any(|v| used_clip_idx.contains(v));
                        if collides {
                            let mut next_sem = used_clip_idx.iter().copied().max().unwrap_or(0) + 1;
                            let mut new_vals = Vec::with_capacity(vals.len());
                            for _ in 0..vals.len() {
                                new_vals.push(next_sem);
                                used_clip_idx.insert(next_sem);
                                next_sem += 1;
                            }
                            max_md_id += 1;
                            let new_id = max_md_id;
                            let items: Vec<String> =
                                new_vals.iter().map(|v| format!("i32 {v}")).collect();
                            appended_mds.push(format!("!{new_id} = !{{{}}}\n", items.join(", ")));
                            let start = after_pos + ws;
                            let end = start + 1 + dlen;
                            ref_replacements.push((start, end, format!("!{new_id}")));
                        } else {
                            for &v in vals {
                                used_clip_idx.insert(v);
                            }
                        }
                    }
                }
            }
        }
        at += 18;
    }
    if n == 0 {
        return (0, None);
    }
    if !ref_replacements.is_empty() {
        for (start, end, rep) in ref_replacements.into_iter().rev() {
            work.splice(start..end, rep.into_bytes());
        }
        if !work.ends_with(b"\n") {
            work.push(b'\n');
        }
        for md in appended_mds {
            work.extend_from_slice(md.as_bytes());
        }
    }
    (n, Some(work))
}

pub fn dxil_seam_rewrite_cull(ir: &[u8], out: &mut [u8], mut written: Option<&mut usize>) -> c_int {
    if let Some(w) = written.as_deref_mut() {
        *w = 0;
    }
    let (n, maybe_vec) = rewrite_cull_vec(ir);
    if let Some(vec) = maybe_vec {
        write_out(&vec, out, written);
    }
    n
}

fn rewrite_const_div_vec(ir: &[u8]) -> (c_int, Option<Vec<u8>>) {
    if ir.is_empty() {
        return (0, None);
    }
    if !contains_subslice(ir, b"udiv ")
        && !contains_subslice(ir, b"sdiv ")
        && !contains_subslice(ir, b"urem ")
        && !contains_subslice(ir, b"srem ")
    {
        return (0, None);
    }
    let lines = split_lines_exact(ir);
    let mut out_lines: Vec<Vec<u8>> = Vec::with_capacity(lines.len() + 16);
    let mut n: c_int = 0;

    for &l in &lines {
        if contains_subslice(l, b"div ") || contains_subslice(l, b"rem ") {
            let mut i = 0usize;
            while i < l.len() && (l[i] == b' ' || l[i] == b'\t') {
                i += 1;
            }
            if i < l.len()
                && l[i] == b'%'
                && let Some(eq_rel) = find_subslice(&l[i..], b" = ")
            {
                let eq = i + eq_rel;
                let lhs = &l[i..eq];
                if !lhs.contains(&b' ') && !lhs.contains(&b'\t') {
                    let mut p = eq + 3;
                    if p + 5 <= l.len()
                        && matches!(&l[p..p + 5], b"udiv " | b"sdiv " | b"urem " | b"srem ")
                    {
                        let op = &l[p..p + 4];
                        p += 5;
                        let ex: &[u8] = if p + 6 <= l.len() && &l[p..p + 6] == b"exact " {
                            p += 6;
                            b" exact"
                        } else {
                            b""
                        };
                        if p + 4 <= l.len() && &l[p..p + 4] == b"i32 " {
                            p += 4;
                            let cstart = p;
                            if p < l.len() && l[p] == b'-' {
                                p += 1;
                            }
                            let dstart = p;
                            while p < l.len() && l[p].is_ascii_digit() {
                                p += 1;
                            }
                            if p > dstart {
                                let cval = &l[cstart..p];
                                while p < l.len() && (l[p] == b' ' || l[p] == b'\t') {
                                    p += 1;
                                }
                                if cval != b"0" && cval != b"-0" && p < l.len() && l[p] == b',' {
                                    p += 1;
                                    while p < l.len() && (l[p] == b' ' || l[p] == b'\t') {
                                        p += 1;
                                    }
                                    if p < l.len() && l[p] == b'%' {
                                        let rstart = p;
                                        while p < l.len()
                                            && !matches!(l[p], b',' | b' ' | b'\t' | b'\r')
                                        {
                                            p += 1;
                                        }
                                        if p > rstart + 1 {
                                            let ind = &l[..i];
                                            let rhs = &l[rstart..p];
                                            let tail = &l[p..];
                                            let idx_s = n.to_string();
                                            n += 1;

                                            let mut l1 = Vec::with_capacity(ind.len() + 64);
                                            l1.extend_from_slice(ind);
                                            l1.extend_from_slice(b"%__cdiv_a.");
                                            l1.extend_from_slice(idx_s.as_bytes());
                                            l1.extend_from_slice(
                                                b" = call i32 @dx.op.unary.i32(i32 30, i32 ",
                                            );
                                            l1.extend_from_slice(cval);
                                            l1.push(b')');
                                            out_lines.push(l1);

                                            let mut l2 = Vec::with_capacity(ind.len() + 64);
                                            l2.extend_from_slice(ind);
                                            l2.extend_from_slice(b"%__cdiv_b.");
                                            l2.extend_from_slice(idx_s.as_bytes());
                                            l2.extend_from_slice(
                                                b" = call i32 @dx.op.unary.i32(i32 30, i32 %__cdiv_a.",
                                            );
                                            l2.extend_from_slice(idx_s.as_bytes());
                                            l2.push(b')');
                                            out_lines.push(l2);

                                            let mut l3 = Vec::with_capacity(l.len() + 24);
                                            l3.extend_from_slice(ind);
                                            l3.extend_from_slice(lhs);
                                            l3.extend_from_slice(b" = ");
                                            l3.extend_from_slice(op);
                                            l3.extend_from_slice(ex);
                                            l3.extend_from_slice(b" i32 %__cdiv_b.");
                                            l3.extend_from_slice(idx_s.as_bytes());
                                            l3.extend_from_slice(b", ");
                                            l3.extend_from_slice(rhs);
                                            l3.extend_from_slice(tail);
                                            out_lines.push(l3);
                                            continue;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        out_lines.push(l.to_vec());
    }

    if n == 0 {
        return (0, None);
    }

    let mut text: Vec<u8> = Vec::with_capacity(ir.len() + (n as usize) * 140);
    let mut attr_rn: Vec<u8> = Vec::new();
    let mut has_decl = false;
    for l in &out_lines {
        if !has_decl && contains_subslice(l, b"declare i32 @dx.op.unary.i32(") {
            has_decl = true;
        }
        if attr_rn.is_empty()
            && l.starts_with(b"attributes #")
            && contains_subslice(l, b"nounwind")
            && contains_subslice(l, b"readnone")
            && l.len() > 11
            && let Some(sp_rel) = l[11..].iter().position(|&c| c == b' ')
        {
            attr_rn.push(b' ');
            attr_rn.extend_from_slice(&l[11..11 + sp_rel]);
        }
        text.extend_from_slice(l);
        text.push(b'\n');
    }

    if !has_decl {
        let mut decl = Vec::with_capacity(48 + attr_rn.len());
        decl.extend_from_slice(b"declare i32 @dx.op.unary.i32(i32, i32)");
        decl.extend_from_slice(&attr_rn);
        decl.push(b'\n');
        if let Some(at) = find_subslice(&text, b"\ndeclare ") {
            text.splice(at + 1..at + 1, decl);
        } else if let Some(at) = find_subslice(&text, b"\nattributes #") {
            text.splice(at + 1..at + 1, decl);
        } else {
            text.extend_from_slice(&decl);
        }
    }

    (n, Some(text))
}

pub fn dxil_seam_rewrite_const_div(
    ir: &[u8],
    out: &mut [u8],
    mut written: Option<&mut usize>,
) -> c_int {
    if let Some(w) = written.as_deref_mut() {
        *w = 0;
    }
    let (n, maybe_vec) = rewrite_const_div_vec(ir);
    if let Some(vec) = maybe_vec {
        write_out(&vec, out, written);
    }
    n
}

fn is_c_space(b: u8) -> bool {
    matches!(b, b' ' | b'\t' | b'\n' | b'\r' | 0x0b | 0x0c)
}

fn c_nul_prefix(s: &[u8]) -> &[u8] {
    match s.iter().position(|&b| b == 0) {
        Some(z) => &s[..z],
        None => s,
    }
}

fn c_strtol_10(s: &[u8]) -> (i64, usize, bool) {
    let s = c_nul_prefix(s);
    let mut i = 0usize;
    while i < s.len() && is_c_space(s[i]) {
        i += 1;
    }
    let mut neg = false;
    if i < s.len() && (s[i] == b'+' || s[i] == b'-') {
        neg = s[i] == b'-';
        i += 1;
    }
    let dstart = i;
    let mut acc: u128 = 0;
    let max_abs: u128 = if neg {
        (i64::MAX as u128) + 1
    } else {
        i64::MAX as u128
    };
    let mut overflow = false;
    while i < s.len() && s[i].is_ascii_digit() {
        let d = u128::from(s[i] - b'0');
        if !overflow {
            acc = acc.saturating_mul(10).saturating_add(d);
            if acc > max_abs {
                overflow = true;
            }
        }
        i += 1;
    }
    if i == dstart {
        return (0, 0, false);
    }
    let val = if overflow {
        if neg { i64::MIN } else { i64::MAX }
    } else if neg {
        if acc == (i64::MAX as u128) + 1 {
            i64::MIN
        } else {
            -(acc as i64)
        }
    } else {
        acc as i64
    };
    (val, i, true)
}

fn label_of_line(line: &[u8]) -> i64 {
    let cs = c_nul_prefix(line);
    if line.len() >= 10 && &line[..10] == b"; <label>:" {
        let after = c_nul_prefix(&line[10..]);
        let (n, _, _) = c_strtol_10(after);
        return n;
    }
    if !line.is_empty() && line[0].is_ascii_digit() {
        let (n, end, ok) = c_strtol_10(cs);
        if ok && cs.get(end) == Some(&b':') {
            return n;
        }
    }
    -1
}

fn skip_c_ws(s: &[u8], mut i: usize) -> usize {
    while i < s.len() && is_c_space(s[i]) {
        i += 1;
    }
    i
}

fn match_lit(s: &[u8], i: usize, lit: &[u8]) -> Option<usize> {
    if s.get(i..i.checked_add(lit.len())?) == Some(lit) {
        Some(i + lit.len())
    } else {
        None
    }
}

fn scan_63_non_comma(s: &[u8], i: usize) -> Option<(&[u8], usize)> {
    let mut end = i;
    while end < s.len() && end - i < 63 && s[end] != b',' {
        end += 1;
    }
    if end == i {
        None
    } else {
        Some((&s[i..end], end))
    }
}

fn sscanf_br_cond(br: &[u8]) -> Option<&[u8]> {
    let s = c_nul_prefix(br);
    let i = skip_c_ws(s, 0);
    let i = match_lit(s, i, b"br")?;
    let i = skip_c_ws(s, i);
    let i = match_lit(s, i, b"i1")?;
    let i = skip_c_ws(s, i);
    let (c, _) = scan_63_non_comma(s, i)?;
    Some(c)
}

fn sscanf_icmp_eq_const(def_c: &[u8]) -> Option<(&[u8], i64)> {
    let s = c_nul_prefix(def_c);
    let i = match_lit(s, 0, b"icmp")?;
    let i = skip_c_ws(s, i);
    let i = match_lit(s, i, b"eq")?;
    let i = skip_c_ws(s, i);
    let i = match_lit(s, i, b"i32")?;
    let i = skip_c_ws(s, i);
    let (v, i) = scan_63_non_comma(s, i)?;
    let i = match_lit(s, i, b",")?;
    let i = skip_c_ws(s, i);
    let (k, _, ok) = c_strtol_10(&s[i..]);
    if !ok {
        return None;
    }
    Some((v, k))
}

fn sscanf_cond_br_labels(line: &[u8]) -> Option<(&[u8], i64, i64)> {
    let s = c_nul_prefix(line);
    let i = skip_c_ws(s, 0);
    let i = match_lit(s, i, b"br")?;
    let i = skip_c_ws(s, i);
    let i = match_lit(s, i, b"i1")?;
    let i = skip_c_ws(s, i);
    let (cond, i) = scan_63_non_comma(s, i)?;
    let i = match_lit(s, i, b",")?;
    let i = skip_c_ws(s, i);
    let i = match_lit(s, i, b"label")?;
    let i = skip_c_ws(s, i);
    let i = match_lit(s, i, b"%")?;
    let (a, used_a, ok_a) = c_strtol_10(&s[i..]);
    if !ok_a {
        return None;
    }
    let i = i + used_a;
    let i = match_lit(s, i, b",")?;
    let i = skip_c_ws(s, i);
    let i = match_lit(s, i, b"label")?;
    let i = skip_c_ws(s, i);
    let i = match_lit(s, i, b"%")?;
    let (b, _, ok_b) = c_strtol_10(&s[i..]);
    if !ok_b {
        return None;
    }
    Some((cond, a, b))
}

fn is_counted_loop(br: &[u8], defs: &HashMap<Vec<u8>, Vec<u8>>) -> bool {
    let Some(c) = sscanf_br_cond(br) else {
        return false;
    };
    let Some(def_c) = defs.get(c) else {
        return false;
    };
    let Some((v, _k)) = sscanf_icmp_eq_const(def_c) else {
        return false;
    };
    let Some(inc_raw) = defs.get(v) else {
        return false;
    };
    let inc = c_nul_prefix(inc_raw);
    inc.len() > 3 && inc.starts_with(b"add ") && inc.ends_with(b", 1")
}

fn rewrite_ps_returns_vec(ir: &[u8]) -> (c_int, Option<Vec<u8>>) {
    if ir.is_empty() {
        return (0, None);
    }
    let Some(def) = find_subslice(ir, b"\ndefine void @") else {
        return (0, None);
    };
    let Some(end_rel) = find_subslice(&ir[def..], b"\n}\n") else {
        return (0, None);
    };
    let end = def + end_rel;
    let body = &ir[def..end];

    const DERIV: &[&[u8]] = &[
        b"@dx.op.sample.",
        b"@dx.op.sampleBias.",
        b"@dx.op.sampleCmp.",
        b"@dx.op.sampleCmpBias.",
        b"@dx.op.calculateLOD.",
        b"@dx.op.unary.f32(i32 83,",
        b"@dx.op.unary.f32(i32 84,",
        b"@dx.op.unary.f32(i32 85,",
        b"@dx.op.unary.f32(i32 86,",
        b"@dx.op.unary.f16(i32 8",
    ];
    if !DERIV.iter().any(|p| contains_subslice(body, p)) {
        return (0, None);
    }

    let lines = split_lines_exact(body);
    let mut defs: HashMap<Vec<u8>, Vec<u8>> = HashMap::new();
    for &l in &lines {
        if l.len() > 4
            && l[2] == b'%'
            && let Some(eq) = find_subslice(l, b" = ")
            && eq >= 2
        {
            let key = c_nul_prefix(&l[2..eq]).to_vec();
            let val = c_nul_prefix(&l[eq + 3..]).to_vec();
            defs.insert(key, val);
        }
    }

    let mut rets: HashSet<i64> = HashSet::new();
    let mut cur: i64 = 0;
    for &l in &lines {
        let lbl = label_of_line(l);
        if lbl >= 0 {
            cur = lbl;
        }
        if l == b"  ret void" {
            rets.insert(cur);
        }
        if !l.starts_with(b"  br ") {
            continue;
        }
        let br = match find_subslice(l, b", !") {
            Some(md) => &l[..md],
            None => l,
        };
        let mut at = 0usize;
        while at + 7 <= br.len() {
            let Some(rel) = find_subslice(&br[at..], b"label %") else {
                break;
            };
            let hit = at + rel;
            let (target, _, _) = c_strtol_10(&br[hit + 7..]);
            if target <= cur && !is_counted_loop(br, &defs) {
                return (0, None);
            }
            at = hit + 7;
        }
    }

    let mut n: c_int = 0;
    let mut body_out: Vec<u8> = Vec::with_capacity(body.len() + 256);
    for &l in &lines {
        if l.starts_with(b"  br i1 ")
            && let Some((cond, a, b)) = sscanf_cond_br_labels(l)
            && rets.contains(&a) != rets.contains(&b)
        {
            if rets.contains(&b) {
                let ns = n.to_string();
                let as_ = a.to_string();
                body_out.extend_from_slice(b"  %rtd.");
                body_out.extend_from_slice(ns.as_bytes());
                body_out.extend_from_slice(b" = xor i1 ");
                body_out.extend_from_slice(cond);
                body_out.extend_from_slice(b", true\n  call void @dx.op.discard(i32 82, i1 %rtd.");
                body_out.extend_from_slice(ns.as_bytes());
                body_out.extend_from_slice(b")\n  br label %");
                body_out.extend_from_slice(as_.as_bytes());
                body_out.push(b'\n');
            } else {
                let bs = b.to_string();
                body_out.extend_from_slice(b"  call void @dx.op.discard(i32 82, i1 ");
                body_out.extend_from_slice(cond);
                body_out.extend_from_slice(b")\n  br label %");
                body_out.extend_from_slice(bs.as_bytes());
                body_out.push(b'\n');
            }
            n += 1;
            continue;
        }
        body_out.extend_from_slice(l);
        body_out.push(b'\n');
    }

    if n == 0 {
        return (0, None);
    }
    body_out.pop();

    let mut text: Vec<u8> = Vec::with_capacity(ir.len() + 256);
    text.extend_from_slice(&ir[..def]);
    text.extend_from_slice(&body_out);
    text.extend_from_slice(&ir[end..]);

    if !contains_subslice(&text, b"declare void @dx.op.discard(") {
        let at = find_subslice(&text, b"\nattributes ").or_else(|| find_subslice(&text, b"\n!"));
        let Some(pos) = at else {
            return (0, None);
        };
        const DISC_DECL: &[u8] =
            b"declare void @dx.op.discard(i32, i1) #95\n\nattributes #95 = { nounwind }\n";
        text.splice(pos + 1..pos + 1, DISC_DECL.iter().copied());
    }

    (n, Some(text))
}

pub fn dxil_seam_rewrite_ps_returns(
    ir: &[u8],
    out: &mut [u8],
    mut written: Option<&mut usize>,
) -> c_int {
    if let Some(w) = written.as_deref_mut() {
        *w = 0;
    }
    let (n, maybe_vec) = rewrite_ps_returns_vec(ir);
    if let Some(vec) = maybe_vec {
        write_out(&vec, out, written);
    }
    n
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn cull_distance_scan_and_rewrite() {
        assert_eq!(dxil_seam_uses_cull_distance(b"xxSV_CullDistanceyy"), 1);
        assert_eq!(dxil_seam_uses_cull_distance(b"SV_ClipDistance"), 0);

        let src = b"!0 = !{i32 0, !\"SV_CullDistance\", i8 4, i8 7, !1}\n";
        let mut buf = vec![0u8; src.len()];
        let mut w = 0usize;
        assert_eq!(dxil_seam_rewrite_cull(src, &mut buf, Some(&mut w)), 1);
        assert_eq!(w, src.len());
        assert_eq!(
            &buf[..w],
            b"!0 = !{i32 0, !\"SV_ClipDistance\", i8 4, i8 6, !1}\n"
        );
    }

    #[test]
    fn const_div_and_ps_returns_rewrites() {
        let ir = b"define void @main(i32 %x) {\n  %q = udiv i32 42, %x\n  ret void\n}\nattributes #0 = { nounwind readnone }\n";
        let mut out = vec![0u8; 512];
        let mut w = 0usize;
        assert_eq!(dxil_seam_rewrite_const_div(ir, &mut out, Some(&mut w)), 1);
        let s = std::str::from_utf8(&out[..w]).unwrap_or("");
        assert!(s.contains("@dx.op.unary.i32(i32 30, i32 42)"));
        assert!(s.contains("declare i32 @dx.op.unary.i32(i32, i32) #0"));

        let ps = b"; m\ndefine void @ps() {\n  %d = call float @dx.op.unary.f32(i32 83, float 1.0)\n  br i1 %c, label %10, label %20\n10:\n  call void @u()\n  br label %20\n20:\n  ret void\n}\n!0 = !{i32 1}\n";
        let mut pout = vec![0u8; 512];
        let mut pw = 0usize;
        assert_eq!(
            dxil_seam_rewrite_ps_returns(ps, &mut pout, Some(&mut pw)),
            1
        );
        let ps_out = std::str::from_utf8(&pout[..pw]).unwrap_or("");
        assert!(ps_out.contains("call void @dx.op.discard(i32 82, i1 %rtd.0)"));
    }
}
