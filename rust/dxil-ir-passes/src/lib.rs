#![forbid(unsafe_code)]

use std::collections::{BTreeMap, HashMap, HashSet};

const LOGIC_OP_SPACE: u32 = 0x4C4F50;

fn split_lines_exact(s: &str) -> Vec<&str> {
    s.split('\n').collect()
}

fn is_ident_byte(b: u8) -> bool {
    b.is_ascii_alphanumeric() || b == b'_' || b == b'.'
}

fn is_word_byte(b: u8) -> bool {
    b.is_ascii_alphanumeric() || b == b'_'
}

fn is_regex_ws(b: u8) -> bool {
    matches!(b, b' ' | b'\t' | b'\n' | b'\r' | 0x0b | 0x0c)
}

fn skip_ws(s: &str, mut i: usize) -> usize {
    let b = s.as_bytes();
    while i < b.len() && is_regex_ws(b[i]) {
        i += 1;
    }
    i
}

fn require_ws1(s: &str, i: usize) -> Option<usize> {
    let j = skip_ws(s, i);
    if j > i { Some(j) } else { None }
}

fn eat_lit(s: &str, i: usize, lit: &str) -> Option<usize> {
    if s.get(i..)?.starts_with(lit) {
        Some(i + lit.len())
    } else {
        None
    }
}

fn parse_ssa_ident(s: &str, i: usize) -> Option<(&str, usize)> {
    let b = s.as_bytes();
    if b.get(i) != Some(&b'%') {
        return None;
    }
    let mut j = i + 1;
    while j < b.len() && is_ident_byte(b[j]) {
        j += 1;
    }
    if j > i + 1 { Some((&s[i..j], j)) } else { None }
}

fn parse_bang_digits(s: &str, i: usize) -> Option<(&str, usize)> {
    let b = s.as_bytes();
    if b.get(i) != Some(&b'!') {
        return None;
    }
    let mut j = i + 1;
    while j < b.len() && b[j].is_ascii_digit() {
        j += 1;
    }
    if j > i + 1 { Some((&s[i..j], j)) } else { None }
}

fn parse_uint_str(s: &str, i: usize) -> Option<(&str, usize)> {
    let b = s.as_bytes();
    let mut j = i;
    while j < b.len() && b[j].is_ascii_digit() {
        j += 1;
    }
    if j > i { Some((&s[i..j], j)) } else { None }
}

fn parse_sint_str(s: &str, i: usize) -> Option<(&str, usize)> {
    let b = s.as_bytes();
    let mut j = i;
    if b.get(j) == Some(&b'-') {
        j += 1;
    }
    let dstart = j;
    while j < b.len() && b[j].is_ascii_digit() {
        j += 1;
    }
    if j > dstart {
        Some((&s[i..j], j))
    } else {
        None
    }
}

fn parse_non_comma(s: &str, i: usize) -> Option<(&str, usize)> {
    let rest = s.get(i..)?;
    let len = rest.find(',').unwrap_or(rest.len());
    if len > 0 {
        Some((&s[i..i + len], i + len))
    } else {
        None
    }
}

fn parse_non_rparen(s: &str, i: usize) -> Option<(&str, usize)> {
    let rest = s.get(i..)?;
    let len = rest.find(')')?;
    if len > 0 {
        Some((&s[i..i + len], i + len))
    } else {
        None
    }
}

fn for_each_ssa_token<'a, F: FnMut(usize, &'a str)>(line: &'a str, mut f: F) {
    let b = line.as_bytes();
    let mut i = 0usize;
    while i + 1 < b.len() {
        if b[i] == b'%' && is_ident_byte(b[i + 1]) {
            let mut j = i + 2;
            while j < b.len() && is_ident_byte(b[j]) {
                j += 1;
            }
            f(i, &line[i..j]);
            i = j;
        } else {
            i += 1;
        }
    }
}

fn parse_dxil_res_record(line: &str) -> Option<(i32, &str, i32)> {
    let mut search_from = 0usize;
    while let Some(rel) = line.get(search_from..)?.find("!{i32 ") {
        let start = search_from + rel;
        search_from = start + 6;
        let Some((rid_s, i)) = parse_uint_str(line, start + 6) else {
            continue;
        };
        let Some(ty_start) = eat_lit(line, i, ", ") else {
            continue;
        };
        let mut star_from = ty_start;
        while let Some(srel) = line.get(star_from..)?.find("* undef, !\"") {
            let star_pos = star_from + srel;
            star_from = star_pos + 1;
            let ty = &line[ty_start..star_pos];
            let name_start = star_pos + "* undef, !\"".len();
            let Some(qrel) = line.get(name_start..)?.find('"') else {
                break;
            };
            let p = name_start + qrel + 1;
            let Some(p) = eat_lit(line, p, ", i32 ") else {
                continue;
            };
            let Some((_, p)) = parse_sint_str(line, p) else {
                continue;
            };
            let Some(p) = eat_lit(line, p, ", i32 ") else {
                continue;
            };
            let Some((_, p)) = parse_sint_str(line, p) else {
                continue;
            };
            let Some(p) = eat_lit(line, p, ", i32 ") else {
                continue;
            };
            let Some((_, p)) = parse_sint_str(line, p) else {
                continue;
            };
            let Some(p) = eat_lit(line, p, ", i32 ") else {
                continue;
            };
            let Some((rk_s, _)) = parse_uint_str(line, p) else {
                continue;
            };
            let (Ok(rid), Ok(rk)) = (rid_s.parse::<i32>(), rk_s.parse::<i32>()) else {
                continue;
            };
            return Some((rid, ty, rk));
        }
    }
    None
}

fn match_braced_single_node(s: &str) -> Option<&str> {
    let i = eat_lit(s, 0, "{")?;
    let (nd, i) = parse_bang_digits(s, i)?;
    let i = eat_lit(s, i, "}")?;
    if i == s.len() { Some(nd) } else { None }
}

fn find_braced_single_node(s: &str) -> Option<&str> {
    let b = s.as_bytes();
    let mut i = 0usize;
    while i < b.len() {
        if b[i] == b'{'
            && let Some((nd, j)) = parse_bang_digits(s, i + 1)
            && b.get(j) == Some(&b'}')
        {
            return Some(nd);
        }
        i += 1;
    }
    None
}

fn parse_annotate_handle(line: &str) -> Option<(&str, i32, i32)> {
    let i = skip_ws(line, 0);
    let (h, i) = parse_ssa_ident(line, i)?;
    let i = eat_lit(
        line,
        i,
        " = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle ",
    )?;
    let (_, i) = parse_non_comma(line, i)?;
    let i = eat_lit(line, i, ", %dx.types.ResourceProperties { i32 ")?;
    let (p0_s, i) = parse_sint_str(line, i)?;
    let i = eat_lit(line, i, ", i32 ")?;
    let (p1_s, i) = parse_sint_str(line, i)?;
    let _ = eat_lit(line, i, " })")?;
    Some((h, p0_s.parse().ok()?, p1_s.parse().ok()?))
}

fn parse_create_handle(line: &str) -> Option<(&str, i32, i32)> {
    let i = skip_ws(line, 0);
    let (h, i) = parse_ssa_ident(line, i)?;
    let i = eat_lit(
        line,
        i,
        " = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 ",
    )?;
    let (cls_s, i) = parse_uint_str(line, i)?;
    let i = eat_lit(line, i, ", i32 ")?;
    let (rid_s, i) = parse_uint_str(line, i)?;
    let _ = eat_lit(line, i, ",")?;
    Some((h, cls_s.parse().ok()?, rid_s.parse().ok()?))
}

fn parse_declare_attr<'a>(line: &'a str, allowed_ops: &[&str]) -> Option<&'a str> {
    let i = eat_lit(line, 0, "declare ")?;
    let rest = line.get(i..)?;
    let at_rel = rest.find('@')?;
    let at_pos = i + at_rel;
    let i = eat_lit(line, at_pos, "@dx.op.")?;
    let mut after_op = None;
    for &op in allowed_ops {
        if let Some(j) = eat_lit(line, i, op) {
            after_op = Some(j);
            break;
        }
    }
    let mut i = after_op?;
    let b = line.as_bytes();
    if b.get(i) == Some(&b'.') {
        i += 1;
    }
    while i < b.len() && is_word_byte(b[i]) {
        i += 1;
    }
    let i = eat_lit(line, i, "(")?;

    let sp_hash = line.rfind(") #")?;
    if sp_hash < i {
        return None;
    }
    let attr = &line[sp_hash + 2..];
    if attr.len() > 1 && attr.as_bytes()[0] == b'#' && attr[1..].bytes().all(|c| c.is_ascii_digit())
    {
        Some(attr)
    } else {
        None
    }
}

fn replace_all_substr(hay: &mut String, from: &str, to: &str) {
    if from.is_empty() || !hay.contains(from) {
        return;
    }
    *hay = hay.replace(from, to);
}

struct Atomic32Match<'a> {
    res: &'a str,
    handle: &'a str,
    c0: &'a str,
    c1: &'a str,
    c2: &'a str,
    val: &'a str,
}

fn parse_vsm_atomic32(line: &str) -> Option<Atomic32Match<'_>> {
    let i = eat_lit(line, 0, "  ")?;
    let (res, i) = parse_ssa_ident(line, i)?;
    let i = eat_lit(
        line,
        i,
        " = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle ",
    )?;
    let (handle, i) = parse_ssa_ident(line, i)?;
    let i = eat_lit(line, i, ", i32 7, i32 ")?;
    let (c0, i) = parse_non_comma(line, i)?;
    let i = eat_lit(line, i, ", i32 ")?;
    let (c1, i) = parse_non_comma(line, i)?;
    let i = eat_lit(line, i, ", i32 ")?;
    let (c2, i) = parse_non_comma(line, i)?;
    let i = eat_lit(line, i, ", i32 ")?;
    let (val, i) = parse_non_rparen(line, i)?;
    let _ = eat_lit(line, i, ")")?;
    Some(Atomic32Match {
        res,
        handle,
        c0,
        c1,
        c2,
        val,
    })
}

pub fn rewrite_vsm_earlyz(ir: &str) -> (i32, Option<String>) {
    if !ir.contains("@dx.op.atomicBinOp.i32(i32 78,") {
        return (0, None);
    }
    let lines = split_lines_exact(ir);
    let mut node: HashMap<&str, usize> = HashMap::new();
    for (i, &l) in lines.iter().enumerate() {
        let b = l.as_bytes();
        if b.len() > 1 && b[0] == b'!' && b[1].is_ascii_digit() {
            let k = &l[..l.find(' ').unwrap_or(l.len())];
            node.insert(k, i);
        }
    }

    let mut tex_uav_ranges: HashSet<i32> = HashSet::new();
    for &l in &lines {
        if !l.starts_with("!dx.resources = ") {
            continue;
        }
        let Some(bpos) = l.find('{') else {
            continue;
        };
        let mut body = &l[bpos..];
        if let Some(ind) = match_braced_single_node(body)
            && let Some(&ni) = node.get(ind)
        {
            let nl = lines[ni];
            let Some(nbpos) = nl.find('{') else {
                continue;
            };
            body = &nl[nbpos..];
        }

        if body.starts_with('{')
            && let Some((_, after_first)) = parse_non_comma(body, 1)
            && let Some(p) = eat_lit(body, after_first, ", ")
            && let Some((uav_id, p)) = parse_bang_digits(body, p)
            && eat_lit(body, p, ", ").is_some()
            && let Some(&uav_idx) = node.get(uav_id)
        {
            let ul = lines[uav_idx];
            if let Some(ub) = ul.find('{') {
                let slice = &ul[ub..];
                let sb = slice.as_bytes();
                let mut k = 0usize;
                while k < sb.len() {
                    if let Some((ref_id, next_k)) = parse_bang_digits(slice, k) {
                        if let Some(&ri) = node.get(ref_id)
                            && let Some((rid, _ty, rk)) = parse_dxil_res_record(lines[ri])
                            && (rk == 2 || rk == 7)
                        {
                            tex_uav_ranges.insert(rid);
                        }
                        k = next_k;
                    } else {
                        k += 1;
                    }
                }
            }
        }
    }

    let mut tex_handles: HashSet<&str> = HashSet::new();
    let mut uses: HashMap<&str, usize> = HashMap::new();
    for &l in &lines {
        if let Some((h, props, _)) = parse_annotate_handle(l) {
            let kind = props & 0xff;
            if (props & 0x1000) != 0 && (kind == 2 || kind == 7) {
                tex_handles.insert(h);
            }
        } else if let Some((h, cls, rid)) = parse_create_handle(l)
            && cls == 1
            && tex_uav_ranges.contains(&rid)
        {
            tex_handles.insert(h);
        }
        for_each_ssa_token(l, |_, tok| {
            *uses.entry(tok).or_insert(0) += 1;
        });
    }
    if tex_handles.is_empty() {
        return (0, None);
    }

    let mut out: Vec<String> = Vec::with_capacity(lines.len() + 32);
    let mut n: i32 = 0;
    let mut cur_orig = String::from("0");
    let mut last_block: BTreeMap<String, String> = BTreeMap::new();

    for &l in &lines {
        if l.starts_with("define ") {
            cur_orig.clear();
            cur_orig.push('0');
        } else if l.starts_with("; <label>:") {
            if let Some((d, _)) = parse_uint_str(l, 10) {
                cur_orig.clear();
                cur_orig.push_str(d);
            }
        } else if l.as_bytes().first().is_some_and(|c| c.is_ascii_digit())
            && let Some((d, j)) = parse_uint_str(l, 0)
            && l.as_bytes().get(j) == Some(&b':')
        {
            cur_orig.clear();
            cur_orig.push_str(d);
        }

        if let Some(m) = parse_vsm_atomic32(l)
            && tex_handles.contains(m.handle)
            && uses.get(m.res).copied().unwrap_or(0) <= 1
        {
            let idx = n;
            n += 1;
            let p = format!("%vez.{idx}.");
            let blk = format!("vez.{idx}.");
            let (h, c0, c1, c2, val) = (m.handle, m.c0, m.c1, m.c2, m.val);
            out.push(format!(
                "  {p}ld = call %dx.types.ResRet.i32 @dx.op.textureLoad.i32(i32 66, %dx.types.Handle {h}, i32 undef, i32 {c0}, i32 {c1}, i32 {c2}, i32 undef, i32 undef, i32 undef)"
            ));
            out.push(format!(
                "  {p}cur = extractvalue %dx.types.ResRet.i32 {p}ld, 0"
            ));
            out.push(format!("  {p}skip = icmp ule i32 {val}, {p}cur"));
            out.push(format!("  br i1 {p}skip, label %{blk}z, label %{blk}a"));
            out.push(format!("{blk}a:"));
            out.push(format!(
                "  {p}at = call i32 @dx.op.atomicBinOp.i32(i32 78, %dx.types.Handle {h}, i32 7, i32 {c0}, i32 {c1}, i32 {c2}, i32 {val})"
            ));
            out.push(format!("  br label %{blk}z"));
            out.push(format!("{blk}z:"));
            last_block.insert(cur_orig.clone(), format!("{blk}z"));
            out.push(format!("  {} = add i32 {val}, 0", m.res));
            continue;
        }
        out.push(l.to_string());
    }

    if n == 0 {
        return (0, None);
    }

    for l in &mut out {
        if !l.contains(" = phi ") {
            continue;
        }
        for (orig, last) in &last_block {
            let from = format!(", %{orig} ]");
            let to = format!(", %{last} ]");
            replace_all_substr(l, &from, &to);
        }
    }

    let mut attr_ro = String::new();
    for l in &out {
        if let Some(a) = parse_declare_attr(
            l,
            &["textureLoad", "bufferLoad", "rawBufferLoad", "atomicBinOp"],
        ) {
            attr_ro.clear();
            attr_ro.push_str(a);
            if l.contains("textureLoad") {
                break;
            }
        }
    }

    let mut text = String::with_capacity(ir.len() + (n as usize) * 512);
    for l in &out {
        text.push_str(l);
        text.push('\n');
    }
    if !text.contains("%dx.types.ResRet.i32 = type") {
        let Some(t) = text.find("%dx.types.Handle = type") else {
            return (0, None);
        };
        text.insert_str(
            t,
            "%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }\n",
        );
    }
    if !text.contains("declare %dx.types.ResRet.i32 @dx.op.textureLoad.i32(") {
        let Some(at) = text.find("\ndeclare ") else {
            return (0, None);
        };
        let suffix = if attr_ro.is_empty() {
            String::new()
        } else {
            format!(" {attr_ro}")
        };
        let decl = format!(
            "declare %dx.types.ResRet.i32 @dx.op.textureLoad.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i32){suffix}\n"
        );
        text.insert_str(at + 1, &decl);
    }

    (n, Some(text))
}

fn logic_expr(out: &mut Vec<String>, p: &str, op: u32, s: &str, d: &str) -> String {
    let mut emit = |name: &str, rhs: String| -> String {
        let full = format!("{p}{name}");
        out.push(format!("  {full} = {rhs}"));
        full
    };
    match op {
        0 => "0".to_string(),
        1 => "-1".to_string(),
        2 => s.to_string(),
        3 => emit("n", format!("xor i32 {s}, -1")),
        4 => d.to_string(),
        5 => emit("n", format!("xor i32 {d}, -1")),
        6 => emit("o", format!("and i32 {s}, {d}")),
        7 => {
            let o = emit("o", format!("and i32 {s}, {d}"));
            emit("n", format!("xor i32 {o}, -1"))
        }
        8 => emit("o", format!("or i32 {s}, {d}")),
        9 => {
            let o = emit("o", format!("or i32 {s}, {d}"));
            emit("n", format!("xor i32 {o}, -1"))
        }
        10 => emit("o", format!("xor i32 {s}, {d}")),
        11 => {
            let o = emit("o", format!("xor i32 {s}, {d}"));
            emit("n", format!("xor i32 {o}, -1"))
        }
        12 => {
            let i = emit("i", format!("xor i32 {d}, -1"));
            emit("o", format!("and i32 {s}, {i}"))
        }
        13 => {
            let i = emit("i", format!("xor i32 {s}, -1"));
            emit("o", format!("and i32 {i}, {d}"))
        }
        14 => {
            let i = emit("i", format!("xor i32 {d}, -1"));
            emit("o", format!("or i32 {s}, {i}"))
        }
        _ => {
            let i = emit("i", format!("xor i32 {s}, -1"));
            emit("o", format!("or i32 {i}, {d}"))
        }
    }
}

fn parse_ps_sm6_minor(line: &str) -> Option<i32> {
    let (_, i) = parse_bang_digits(line, 0)?;
    let i = eat_lit(line, i, " = !{!\"ps\", i32 6, i32 ")?;
    let (m_s, i) = parse_uint_str(line, i)?;
    let _ = eat_lit(line, i, "}")?;
    m_s.parse().ok()
}

fn parse_sv_target_sig(line: &str) -> Option<(i32, i32, &str)> {
    let (_, i) = parse_bang_digits(line, 0)?;
    let i = eat_lit(line, i, " = !{i32 ")?;
    let (sig_s, i) = parse_uint_str(line, i)?;
    let i = eat_lit(line, i, ", !\"SV_Target\", i8 ")?;
    let (ct_s, i) = parse_uint_str(line, i)?;
    let i = eat_lit(line, i, ", i8 16, ")?;
    let (idx_node, i) = parse_bang_digits(line, i)?;
    let _ = eat_lit(line, i, ",")?;
    Some((sig_s.parse().ok()?, ct_s.parse().ok()?, idx_node))
}

fn find_brace_i32(line: &str) -> Option<i32> {
    let mut from = 0usize;
    while let Some(rel) = line.get(from..)?.find("{i32 ") {
        let p = from + rel + 5;
        from = p;
        if let Some((d, _)) = parse_uint_str(line, p)
            && let Ok(v) = d.parse::<i32>()
        {
            return Some(v);
        }
    }
    None
}

fn find_eq_md_first_slot(line: &str) -> Option<&str> {
    let mut from = 0usize;
    while let Some(rel) = line.get(from..)?.find("= !{") {
        let p = from + rel + 4;
        from = p;
        if let Some(j) = eat_lit(line, p, "null,") {
            let _ = j;
            return Some("null");
        }
        if let Some((nd, j)) = parse_bang_digits(line, p)
            && eat_lit(line, j, ",").is_some()
        {
            return Some(nd);
        }
    }
    None
}

fn match_entrypoint_null_res(line: &str) -> Option<(usize, &str)> {
    let (_, i) = parse_bang_digits(line, 0)?;
    let i = eat_lit(line, i, " = !{")?;
    let (_, i) = parse_non_comma(line, i)?;
    let i = eat_lit(line, i, ", !")?;
    let (_, i) = parse_non_comma(line, i)?;
    let i = eat_lit(line, i, ", ")?;
    let i = if let Some(j) = eat_lit(line, i, "null") {
        j
    } else {
        let (_, j) = parse_bang_digits(line, i)?;
        j
    };
    let prefix_end = eat_lit(line, i, ", ")?;
    let full_end = eat_lit(line, prefix_end, "null")?;
    Some((full_end, &line[..prefix_end]))
}

struct StoreOutputMatch<'a> {
    indent: &'a str,
    sig_s: &'a str,
    sig_id: i32,
    row: &'a str,
    col_s: &'a str,
    col: i32,
    val: &'a str,
}

fn parse_store_output_i32(line: &str) -> Option<StoreOutputMatch<'_>> {
    let i = skip_ws(line, 0);
    let indent = &line[..i];
    let i = eat_lit(line, i, "call void @dx.op.storeOutput.i32(i32 5, i32 ")?;
    let (sig_s, i) = parse_uint_str(line, i)?;
    let i = eat_lit(line, i, ", i32 ")?;
    let b = line.as_bytes();
    let mut j = i;
    while j < b.len() && !is_regex_ws(b[j]) {
        j += 1;
    }
    if j == i || b.get(j - 1) != Some(&b',') {

        return None;
    }
    let row = &line[i..j - 1];
    if row.is_empty() {
        return None;
    }
    let i = eat_lit(line, j, " i8 ")?;
    let (col_s, i) = parse_uint_str(line, i)?;
    let i = eat_lit(line, i, ", i32 ")?;
    let (val, i) = parse_non_rparen(line, i)?;
    let _ = eat_lit(line, i, ")")?;
    Some(StoreOutputMatch {
        indent,
        sig_s,
        sig_id: sig_s.parse().ok()?,
        row,
        col_s,
        col: col_s.parse().ok()?,
        val,
    })
}

pub fn rewrite_logic(ir: &str, ops: &[u32; 8]) -> Result<(i32, Option<String>), String> {
    let mut lines: Vec<String> = split_lines_exact(ir)
        .into_iter()
        .map(String::from)
        .collect();
    for l in &lines {
        if let Some(minor) = parse_ps_sm6_minor(l)
            && minor >= 6
        {
            return Err("logic ops: SM 6.6+ pixel shaders are not rewritten".to_string());
        }
    }

    let mut node: HashMap<String, usize> = HashMap::new();
    let mut max_node: i32 = -1;
    for (i, l) in lines.iter().enumerate() {
        let b = l.as_bytes();
        if b.len() > 1 && b[0] == b'!' && b[1].is_ascii_digit() {
            let key = l[..l.find(' ').unwrap_or(l.len())].to_string();
            if let Some((num_s, _)) = parse_uint_str(l, 1)
                && let Ok(id) = num_s.parse::<i32>()
            {
                max_node = max_node.max(id);
            }
            node.insert(key, i);
        }
    }

    let mut sig_rt: BTreeMap<i32, i32> = BTreeMap::new();
    for l in &lines {
        if let Some((sig_id, ct, idx_node)) = parse_sv_target_sig(l) {
            if ct != 4 && ct != 5 {
                continue;
            }
            let Some(&ni) = node.get(idx_node) else {
                continue;
            };
            let Some(rt) = find_brace_i32(&lines[ni]) else {
                continue;
            };
            if (0..8).contains(&rt) {
                let op = ops[rt as usize];
                if (op & 0x100) != 0 && (op & 0xff) != 2 {
                    sig_rt.insert(sig_id, rt);
                }
            }
        }
    }
    if sig_rt.is_empty() {
        return Ok((0, None));
    }

    let mut res_line_name = String::new();
    for l in &lines {
        if l.starts_with("!dx.resources = !{")
            && let Some(nd) = find_braced_single_node(l)
        {
            res_line_name = nd.to_string();
        }
    }

    let mut srv_count: i32 = 0;
    let mut srv_list = String::new();
    if !res_line_name.is_empty() {
        let Some(&ri) = node.get(&res_line_name) else {
            return Err("logic ops: no resources node".to_string());
        };
        if let Some(slot0) = find_eq_md_first_slot(&lines[ri])
            && slot0 != "null"
        {
            srv_list = slot0.to_string();
            let Some(&ji) = node.get(&srv_list) else {
                return Err("logic ops: no SRV list".to_string());
            };
            let sl = &lines[ji];
            if let Some(brace) = sl.find('{') {
                srv_count = sl[brace + 1..].bytes().filter(|&c| c == b'!').count() as i32;
            }
        }
    }

    let tex_type = "%\"class.Texture2D<unsigned int>\"";
    let mut rt_range: BTreeMap<i32, i32> = BTreeMap::new();
    let mut new_nodes: Vec<String> = Vec::new();
    let mut new_recs = String::new();
    let mut next = max_node + 1;
    let extra = format!("!{next}");
    next += 1;
    new_nodes.push(format!("{extra} = !{{i32 0, i32 5}}"));
    for &rt in sig_rt.values() {
        if rt_range.contains_key(&rt) {
            continue;
        }
        let id = srv_count + (rt_range.len() as i32);
        rt_range.insert(rt, id);
        let rec = format!("!{next}");
        next += 1;
        new_nodes.push(format!(
            "{rec} = !{{i32 {id}, {tex_type}* undef, !\"\", i32 {LOGIC_OP_SPACE}, i32 {rt}, i32 1, i32 2, i32 0, {extra}}}"
        ));
        if !new_recs.is_empty() {
            new_recs.push_str(", ");
        }
        new_recs.push_str(&rec);
    }

    let mut entry_res = String::new();
    if !srv_list.is_empty() {
        let sl = &mut lines[node[&srv_list]];
        if let Some(rb) = sl.rfind('}') {
            sl.insert_str(rb, &format!(", {new_recs}"));
        }
    } else {
        let list = format!("!{next}");
        next += 1;
        new_nodes.push(format!("{list} = !{{{new_recs}}}"));
        if !res_line_name.is_empty() {
            let rl = &mut lines[node[&res_line_name]];
            let Some(b) = rl.find("!{null") else {
                return Err("logic ops: unexpected resources node".to_string());
            };
            rl.replace_range(b..b + 6, &format!("!{{{list}"));
        } else {
            let res = format!("!{next}");
            new_nodes.push(format!("{res} = !{{{list}, null, null, null}}"));
            res_line_name.clone_from(&res);
            entry_res = res;
        }
    }

    let mut have_res_line = false;
    let mut ep_target_node: Option<String> = None;
    for l in &lines {
        if l.starts_with("!dx.resources = ") {
            have_res_line = true;
        }
        if !entry_res.is_empty()
            && l.starts_with("!dx.entryPoints = !{")
            && let Some(nd) = find_braced_single_node(l)
        {
            ep_target_node = Some(nd.to_string());
        }
    }
    if let Some(ep_nd) = ep_target_node {
        let Some(&ei) = node.get(&ep_nd) else {
            return Err("logic ops: unexpected entry point: ".to_string());
        };
        let e = &mut lines[ei];
        if let Some((full_end, prefix)) = match_entrypoint_null_res(e) {
            let repl = format!("{prefix}{entry_res}");
            e.replace_range(0..full_end, &repl);
        } else {
            let preview: String = e.chars().take(120).collect();
            return Err(format!("logic ops: unexpected entry point: {preview}"));
        }
    }

    let mut out: Vec<String> = Vec::with_capacity(lines.len() + 64);
    let mut n: i32 = 0;
    for l in &lines {
        if let Some(m) = parse_store_output_i32(l)
            && let Some(&rt) = sig_rt.get(&m.sig_id)
        {
            let col = m.col;
            let p = format!("%lop{n}");
            let range_id = rt_range[&rt];
            out.push(format!(
                "  {p}h = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 0, i32 {range_id}, i32 {rt}, i1 false)"
            ));
            out.push(format!(
                "  {p}r = call %dx.types.ResRet.i32 @dx.op.textureLoad.i32(i32 66, %dx.types.Handle {p}h, i32 0, i32 0, i32 0, i32 undef, i32 undef, i32 undef, i32 undef)"
            ));
            out.push(format!(
                "  {p}d = extractvalue %dx.types.ResRet.i32 {p}r, {col}"
            ));
            let pd = format!("{p}d");
            let op_word = ops[rt as usize];
            let mut v = logic_expr(&mut out, &p, op_word & 0xff, m.val, &pd);
            let fmt_tag = (op_word >> 16) & 0xff;
            if fmt_tag == 1 {
                out.push(format!("  {p}m = and i32 {v}, 255"));
                v = format!("{p}m");
            } else if fmt_tag == 2 {
                out.push(format!("  {p}m = and i32 {v}, 65535"));
                v = format!("{p}m");
            } else if fmt_tag == 3 {
                let mask = if col == 3 { 3 } else { 1023 };
                out.push(format!("  {p}m = and i32 {v}, {mask}"));
                v = format!("{p}m");
            } else if fmt_tag == 4 {
                out.push(format!("  {p}s1 = shl i32 {v}, 24"));
                out.push(format!("  {p}m = ashr i32 {p}s1, 24"));
                v = format!("{p}m");
            } else if fmt_tag == 5 {
                out.push(format!("  {p}s1 = shl i32 {v}, 16"));
                out.push(format!("  {p}m = ashr i32 {p}s1, 16"));
                v = format!("{p}m");
            }
            out.push(format!(
                "{}call void @dx.op.storeOutput.i32(i32 5, i32 {}, i32 {}, i8 {}, i32 {v})",
                m.indent, m.sig_s, m.row, m.col_s
            ));
            n += 1;
            continue;
        }
        out.push(l.clone());
    }
    if n == 0 {
        return Ok((0, None));
    }

    let mut text = String::with_capacity(ir.len() + 1024);
    for l in &out {
        text.push_str(l);
        text.push('\n');
    }
    if !have_res_line {
        let Some(at) = text.find("!dx.entryPoints = ") else {
            return Err("logic ops: no entry points".to_string());
        };
        text.insert_str(at, &format!("!dx.resources = !{{{res_line_name}}}\n"));
    }
    for nn in &new_nodes {
        text.push_str(nn);
        text.push('\n');
    }

    let add_type = |text: &mut String, decl: &str, name: &str| -> bool {
        if text.contains(&format!("{name} = type")) {
            return true;
        }
        let at = text.find("\n%").or_else(|| text.find("\ndefine "));
        let Some(pos) = at else {
            return false;
        };
        text.insert_str(pos + 1, &format!("{decl}\n"));
        true
    };
    let tex_decl =
        format!("{tex_type} = type {{ i32, %\"class.Texture2D<unsigned int>::mips_type\" }}");
    if !add_type(
        &mut text,
        "%dx.types.Handle = type { i8* }",
        "%dx.types.Handle",
    ) || !add_type(
        &mut text,
        "%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }",
        "%dx.types.ResRet.i32",
    ) || !add_type(&mut text, &tex_decl, tex_type)
        || !add_type(
            &mut text,
            "%\"class.Texture2D<unsigned int>::mips_type\" = type { i32 }",
            "%\"class.Texture2D<unsigned int>::mips_type\"",
        )
    {
        return Err("logic ops: no place for types".to_string());
    }

    let mut decls = String::new();
    if !text.contains("@dx.op.createHandle(i32, i8, i32, i32, i1)") {
        decls.push_str("declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) #97\n");
    }
    if !text.contains("@dx.op.textureLoad.i32(i32, %dx.types.Handle") {
        decls.push_str(
            "declare %dx.types.ResRet.i32 @dx.op.textureLoad.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i32) #97\n",
        );
    }
    if !decls.is_empty() {
        let at = text.find("\nattributes ").or_else(|| text.find("\n!"));
        let Some(pos) = at else {
            return Err("logic ops: no place for declarations".to_string());
        };
        text.insert_str(
            pos + 1,
            &format!("{decls}attributes #97 = {{ nounwind readonly }}\n"),
        );
    }

    Ok((n, Some(text)))
}

fn find_typed_op(line: &str) -> Option<(&str, &str, usize)> {
    let mut from = 0usize;
    while let Some(rel) = line.get(from..)?.find("@dx.op.") {
        let start = from + rel;
        from = start + 7;
        let p = start + 7;
        let ops = [
            "bufferLoad",
            "bufferStore",
            "atomicBinOp",
            "atomicCompareExchange",
        ];
        let mut matched_op: Option<(&str, usize)> = None;
        for &op in &ops {
            if let Some(j) = eat_lit(line, p, op) {
                matched_op = Some((op, j));
                break;
            }
        }
        let Some((op_name, j)) = matched_op else {
            continue;
        };
        let Some(mut k) = eat_lit(line, j, ".") else {
            continue;
        };
        let b = line.as_bytes();
        let wstart = k;
        while k < b.len() && is_word_byte(b[k]) {
            k += 1;
        }
        if k == wstart {
            continue;
        }
        let Some(k) = eat_lit(line, k, "(i32 ") else {
            continue;
        };
        let k = if let Some(x) = eat_lit(line, k, "68") {
            x
        } else if let Some(x) = eat_lit(line, k, "69") {
            x
        } else if let Some(x) = eat_lit(line, k, "78") {
            x
        } else if let Some(x) = eat_lit(line, k, "79") {
            x
        } else {
            continue;
        };
        let Some(k) = eat_lit(line, k, ", %dx.types.Handle ") else {
            continue;
        };
        let Some((handle, k)) = parse_ssa_ident(line, k) else {
            continue;
        };
        let Some(end_off) = eat_lit(line, k, ", ") else {
            continue;
        };
        return Some((op_name, handle, end_off));
    }
    None
}

struct Load32Match<'a> {
    res: &'a str,
    suf: &'a str,
    handle: &'a str,
    idx: &'a str,
    off2: &'a str,
}

fn parse_load32(line: &str) -> Option<Load32Match<'_>> {
    let i = skip_ws(line, 0);
    let (res, i) = parse_ssa_ident(line, i)?;
    let i = skip_ws(line, i);
    let i = eat_lit(line, i, "=")?;
    let i = skip_ws(line, i);
    let i = eat_lit(line, i, "call")?;
    let i = require_ws1(line, i)?;
    let i = eat_lit(line, i, "%dx.types.ResRet.")?;
    let (suf1, i) = if let Some(j) = eat_lit(line, i, "f32") {
        ("f32", j)
    } else {
        ("i32", eat_lit(line, i, "i32")?)
    };
    let i = require_ws1(line, i)?;
    let i = eat_lit(line, i, "@dx.op.bufferLoad.")?;
    let (suf2, i) = if let Some(j) = eat_lit(line, i, "f32") {
        ("f32", j)
    } else {
        ("i32", eat_lit(line, i, "i32")?)
    };
    if suf1 != suf2 {
        return None;
    }
    let i = eat_lit(line, i, "(i32 68, %dx.types.Handle ")?;
    let (handle, i) = parse_ssa_ident(line, i)?;
    let i = eat_lit(line, i, ", i32 ")?;
    let (idx, i) = parse_non_comma(line, i)?;
    let i = eat_lit(line, i, ", i32 ")?;
    let (off2, i) = parse_non_rparen(line, i)?;
    let _ = eat_lit(line, i, ")")?;
    Some(Load32Match {
        res,
        suf: suf1,
        handle,
        idx,
        off2,
    })
}

struct Store32Match<'a> {
    suf: &'a str,
    handle: &'a str,
    idx: &'a str,
    off2: &'a str,
    v: [&'a str; 4],
    mask: i32,
}

fn eat_float_or_i32(s: &str, i: usize) -> Option<usize> {
    eat_lit(s, i, "float ").or_else(|| eat_lit(s, i, "i32 "))
}

fn parse_store32(line: &str) -> Option<Store32Match<'_>> {
    let i = skip_ws(line, 0);
    let i = eat_lit(line, i, "call")?;
    let i = require_ws1(line, i)?;
    let i = eat_lit(line, i, "void")?;
    let i = require_ws1(line, i)?;
    let i = eat_lit(line, i, "@dx.op.bufferStore.")?;
    let (suf, i) = if let Some(j) = eat_lit(line, i, "f32") {
        ("f32", j)
    } else {
        ("i32", eat_lit(line, i, "i32")?)
    };
    let i = eat_lit(line, i, "(i32 69, %dx.types.Handle ")?;
    let (handle, i) = parse_ssa_ident(line, i)?;
    let i = eat_lit(line, i, ", i32 ")?;
    let (idx, i) = parse_non_comma(line, i)?;
    let i = eat_lit(line, i, ", i32 ")?;
    let (off2, i) = parse_non_comma(line, i)?;
    let i = eat_lit(line, i, ", ")?;
    let i = eat_float_or_i32(line, i)?;
    let (v0, i) = parse_non_comma(line, i)?;
    let i = eat_lit(line, i, ", ")?;
    let i = eat_float_or_i32(line, i)?;
    let (v1, i) = parse_non_comma(line, i)?;
    let i = eat_lit(line, i, ", ")?;
    let i = eat_float_or_i32(line, i)?;
    let (v2, i) = parse_non_comma(line, i)?;
    let i = eat_lit(line, i, ", ")?;
    let i = eat_float_or_i32(line, i)?;
    let (v3, i) = parse_non_comma(line, i)?;
    let i = eat_lit(line, i, ", i8 ")?;
    let (mask_s, i) = parse_uint_str(line, i)?;
    let _ = eat_lit(line, i, ")")?;
    Some(Store32Match {
        suf,
        handle,
        idx,
        off2,
        v: [v0, v1, v2, v3],
        mask: mask_s.parse().ok()?,
    })
}

fn parse_extract_resret(line: &str) -> Option<(&str, &str, u32)> {
    let i = skip_ws(line, 0);
    let (dst, i) = parse_ssa_ident(line, i)?;
    let i = skip_ws(line, i);
    let i = eat_lit(line, i, "=")?;
    let i = skip_ws(line, i);
    let i = eat_lit(line, i, "extractvalue")?;
    let i = require_ws1(line, i)?;
    let i = eat_lit(line, i, "%dx.types.ResRet.")?;
    let i = eat_lit(line, i, "f32").or_else(|| eat_lit(line, i, "i32"))?;
    let i = require_ws1(line, i)?;
    let (src, i) = parse_ssa_ident(line, i)?;
    let i = eat_lit(line, i, ",")?;
    let i = skip_ws(line, i);
    let (c_s, _) = parse_uint_str(line, i)?;
    Some((dst, src, c_s.parse().ok()?))
}

fn is_typed_block_label(line: &str) -> Option<&str> {
    if line.starts_with("; <label>:")
        && let Some((d, _)) = parse_uint_str(line, 10)
    {
        return Some(d);
    }
    let b = line.as_bytes();
    if !b.is_empty() && !matches!(b[0], b' ' | b';' | b'!' | b'}') {
        let mut i = 0usize;
        while i < b.len() && (b[i].is_ascii_alphanumeric() || matches!(b[i], b'_' | b'.' | b'$')) {
            i += 1;
        }
        if i > 0 && b.get(i) == Some(&b':') {
            let j = skip_ws(line, i + 1);
            if j == b.len() || b.get(j) == Some(&b';') {
                return Some(&line[..i]);
            }
        }
    }
    None
}

fn iter_ref_or_null(s: &str) -> Vec<&str> {
    let mut out = Vec::new();
    let b = s.as_bytes();
    let mut i = 0usize;
    while i < b.len() {
        if let Some((nd, j)) = parse_bang_digits(s, i) {
            out.push(nd);
            i = j;
        } else if s.get(i..).is_some_and(|r| r.starts_with("null")) {
            out.push("null");
            i += 4;
        } else {
            i += 1;
        }
    }
    out
}

pub fn rewrite_typed(ir: &str) -> Result<(i32, Option<String>), String> {
    let lines = split_lines_exact(ir);
    let mut node: HashMap<&str, usize> = HashMap::new();
    for (i, &l) in lines.iter().enumerate() {
        let b = l.as_bytes();
        if b.len() > 1 && b[0] == b'!' && b[1].is_ascii_digit() {
            node.insert(&l[..l.find(' ').unwrap_or(l.len())], i);
        }
    }

    let mut range_kind: HashMap<(i32, i32), i32> = HashMap::new();
    let mut range_comp: HashMap<(i32, i32), i32> = HashMap::new();
    for &l in &lines {
        if !l.starts_with("!dx.resources = ") {
            continue;
        }
        let Some(bpos) = l.find('{') else {
            continue;
        };
        let mut body = &l[bpos..];
        if let Some(one) = match_braced_single_node(body) {
            let Some(&ni) = node.get(one) else {
                break;
            };
            let nl = lines[ni];
            let Some(nb) = nl.find('{') else {
                break;
            };
            body = &nl[nb..];
        }
        for (cls_usize, tok) in iter_ref_or_null(body).into_iter().enumerate() {
            if tok == "null" || cls_usize > 1 {
                continue;
            }
            let cls = cls_usize as i32;
            let Some(&li) = node.get(tok) else {
                continue;
            };
            let ll = lines[li];
            let Some(lb_pos) = ll.find('{') else {
                continue;
            };
            for jtok in iter_ref_or_null(&ll[lb_pos..]) {
                let Some(&ri) = node.get(jtok) else {
                    continue;
                };
                if let Some((rid, ty, rk)) = parse_dxil_res_record(lines[ri]) {
                    range_kind.insert((cls, rid), rk);
                    if rk == 10 {
                        let cc = if ty.contains(", 4>") {
                            4
                        } else if ty.contains(", 3>") {
                            3
                        } else if ty.contains(", 2>") {
                            2
                        } else if ty.contains("Buffer<") {
                            1
                        } else {
                            0
                        };
                        range_comp.insert((cls, rid), cc);
                    }
                }
            }
        }
    }

    struct FuncInfo<'a> {
        start: usize,
        end: usize,
        kind: HashMap<&'a str, i32>,
        comp: HashMap<&'a str, i32>,
        used_handles: HashSet<&'a str>,
        used_rgb32_handles: HashSet<&'a str>,
        load_ext_mask: HashMap<&'a str, u32>,
        load_def_line: HashMap<&'a str, usize>,
    }

    let mut funcs: Vec<FuncInfo<'_>> = Vec::new();
    let mut idx_scan = 0usize;
    while idx_scan < lines.len() {
        if lines[idx_scan].starts_with("define ") {
            let start = idx_scan;
            let mut j = start + 1;
            while j < lines.len() && lines[j] != "}" {
                j += 1;
            }
            let end = if j < lines.len() { j } else { lines.len() - 1 };
            let mut fi = FuncInfo {
                start,
                end,
                kind: HashMap::new(),
                comp: HashMap::new(),
                used_handles: HashSet::new(),
                used_rgb32_handles: HashSet::new(),
                load_ext_mask: HashMap::new(),
                load_def_line: HashMap::new(),
            };
            for (k, &l) in lines.iter().enumerate().take(fi.end + 1).skip(fi.start) {
                if !l.contains("@dx.op.") {
                    continue;
                }
                if l.contains("annotateHandle")
                    && let Some((h, p0, p1)) = parse_annotate_handle(l)
                {
                    let rk = p0 & 0xff;
                    fi.kind.insert(h, rk);
                    if rk == 10 {
                        fi.comp.insert(h, (p1 >> 8) & 0xf);
                    }
                    continue;
                }
                if l.contains("createHandle")
                    && let Some((h, cls, rid)) = parse_create_handle(l)
                {
                    let key = (cls, rid);
                    if let Some(&rk) = range_kind.get(&key) {
                        fi.kind.insert(h, rk);
                        if let Some(&cc) = range_comp.get(&key) {
                            fi.comp.insert(h, cc);
                        }
                    }
                    continue;
                }
                if fi.kind.is_empty() || (!l.contains("buffer") && !l.contains("atomic")) {
                    continue;
                }
                let Some((_op, h, _end)) = find_typed_op(l) else {
                    continue;
                };
                if fi.kind.get(h) != Some(&10) {
                    continue;
                }
                fi.used_handles.insert(h);
                if l.contains("bufferLoad.")
                    && let Some(m32) = parse_load32(l)
                {
                    fi.used_rgb32_handles.insert(m32.handle);
                    fi.load_ext_mask.insert(m32.res, 0);
                    fi.load_def_line.insert(m32.res, k);
                } else if l.contains("bufferStore.")
                    && let Some(m32) = parse_store32(l)
                {
                    fi.used_rgb32_handles.insert(m32.handle);
                }
            }
            if !fi.load_ext_mask.is_empty() {
                for (k, &l) in lines.iter().enumerate().take(fi.end + 1).skip(fi.start) {
                    if !l.contains('%') {
                        continue;
                    }
                    if l.contains("extractvalue")
                        && let Some((_dst, src, c)) = parse_extract_resret(l)
                        && let Some(mask) = fi.load_ext_mask.get_mut(src)
                    {
                        if c < 5 {
                            *mask |= 1u32 << c;
                        } else {
                            *mask = 0x1f;
                        }
                        continue;
                    }
                    let eq_pos = l.find('=').unwrap_or(0);
                    for_each_ssa_token(l, |pos, tok| {
                        if let Some(mask) = fi.load_ext_mask.get_mut(tok) {
                            if fi.load_def_line.get(tok) == Some(&k) && pos < eq_pos {
                                return;
                            }
                            *mask = 0x1f;
                        }
                    });
                }
                for mask in fi.load_ext_mask.values_mut() {
                    if *mask == 0 {
                        *mask = 1;
                    }
                }
            }
            funcs.push(fi);
            idx_scan = j;
        }
        idx_scan += 1;
    }

    #[derive(Default)]
    struct Hoisted {
        w: String,
        off: String,
        is3: String,
    }

    let mut out: Vec<String> = Vec::with_capacity(lines.len() + 128);
    let mut n: i32 = 0;
    let mut hid: i32 = 0;
    let mut cur_fn: isize = -1;
    let mut fn_out_start: usize = 0;
    let mut cur_orig = String::from("0");
    let mut last_block: BTreeMap<String, String> = BTreeMap::new();
    let mut hoisted: HashMap<String, Hoisted> = HashMap::new();

    let flush_fn_phis =
        |out: &mut Vec<String>, fn_out_start: usize, last_block: &mut BTreeMap<String, String>| {
            if last_block.is_empty() {
                return;
            }
            for pl in out.iter_mut().skip(fn_out_start) {
                if !pl.contains(" = phi ") {
                    continue;
                }
                for (orig, last) in last_block.iter() {
                    let f1 = format!(", %{orig} ]");
                    let t1 = format!(", %{last} ]");
                    replace_all_substr(pl, &f1, &t1);
                    let f2 = format!(", %{orig}]");
                    let t2 = format!(", %{last}]");
                    replace_all_substr(pl, &f2, &t2);
                }
            }
            last_block.clear();
        };

    let get_handle_vars = |h: &str,
                           need_is3: bool,
                           p: &str,
                           hoisted: &HashMap<String, Hoisted>,
                           out: &mut Vec<String>|
     -> (String, String, String) {
        if let Some(hv) = hoisted.get(h)
            && (!need_is3 || !hv.is3.is_empty())
        {
            return (hv.w.clone(), hv.off.clone(), hv.is3.clone());
        }
        out.push(format!(
            "  {p}d = call %dx.types.Dimensions @dx.op.getDimensions(i32 72, %dx.types.Handle {h}, i32 undef)"
        ));
        out.push(format!(
            "  {p}w = extractvalue %dx.types.Dimensions {p}d, 0"
        ));
        out.push(format!("  {p}o = and i32 {p}w, 15"));
        let w_var = format!("{p}w");
        let off_var = format!("{p}o");
        let is3_var = if need_is3 {
            out.push(format!("  {p}f = and i32 {p}w, 16"));
            out.push(format!("  {p}is3 = icmp ne i32 {p}f, 0"));
            format!("{p}is3")
        } else {
            String::new()
        };
        (w_var, off_var, is3_var)
    };

    let mut i = 0usize;
    while i < lines.len() {
        let l = lines[i];
        if l.starts_with("define ") {
            cur_fn += 1;
            fn_out_start = out.len();
            cur_orig.clear();
            cur_orig.push('0');
            last_block.clear();
            hoisted.clear();
            out.push(l.to_string());
            i += 1;
            continue;
        }
        if cur_fn >= 0 && (cur_fn as usize) < funcs.len() && l == "}" {
            out.push(l.to_string());
            flush_fn_phis(&mut out, fn_out_start, &mut last_block);
            i += 1;
            continue;
        }
        if let Some(bname) = is_typed_block_label(l) {
            cur_orig.clear();
            cur_orig.push_str(bname);
        }
        if cur_fn < 0 || (cur_fn as usize) >= funcs.len() || !l.contains("@dx.op.") {
            out.push(l.to_string());
            i += 1;
            continue;
        }
        let fi = &funcs[cur_fn as usize];
        let annot_h = if l.contains("annotateHandle") {
            parse_annotate_handle(l).map(|(h, _, _)| h)
        } else {
            None
        };
        let create_h = if annot_h.is_none() && l.contains("createHandle") {
            parse_create_handle(l).map(|(h, _, _)| h)
        } else {
            None
        };
        if let Some(h) = annot_h.or(create_h) {
            out.push(l.to_string());
            if fi.used_handles.contains(h) && !hoisted.contains_key(h) {
                let hp = format!("%tboH{hid}_");
                hid += 1;
                out.push(format!(
                    "  {hp}d = call %dx.types.Dimensions @dx.op.getDimensions(i32 72, %dx.types.Handle {h}, i32 undef)"
                ));
                out.push(format!(
                    "  {hp}w = extractvalue %dx.types.Dimensions {hp}d, 0"
                ));
                out.push(format!("  {hp}o = and i32 {hp}w, 15"));
                let mut hv = Hoisted {
                    w: format!("{hp}w"),
                    off: format!("{hp}o"),
                    is3: String::new(),
                };
                if fi.used_rgb32_handles.contains(h) {
                    out.push(format!("  {hp}f = and i32 {hp}w, 16"));
                    out.push(format!("  {hp}is3 = icmp ne i32 {hp}f, 0"));
                    hv.is3 = format!("{hp}is3");
                }
                hoisted.insert(h.to_string(), hv);
            }
            i += 1;
            continue;
        }

        if fi.kind.is_empty() || (!l.contains("buffer") && !l.contains("atomic")) {
            out.push(l.to_string());
            i += 1;
            continue;
        }
        let Some((op_name, op_handle, op_end)) = find_typed_op(l) else {
            out.push(l.to_string());
            i += 1;
            continue;
        };
        if fi.kind.get(op_handle) != Some(&10) {
            out.push(l.to_string());
            i += 1;
            continue;
        }

        if l.contains("bufferLoad.")
            && let Some(m32) = parse_load32(l)
        {
            let (res, suf, h, idx, off2) = (m32.res, m32.suf, m32.handle, m32.idx, m32.off2);
            let el = if suf == "f32" { "float" } else { "i32" };
            let zero = if suf == "f32" { "0.000000e+00" } else { "0" };
            let one = if suf == "f32" { "1.000000e+00" } else { "1" };
            let cmp_nz = if suf == "f32" { "fcmp une" } else { "icmp ne" };
            let rty = format!("%dx.types.ResRet.{suf}");
            let emask = fi.load_ext_mask.get(res).copied().unwrap_or(0x1f);

            if (emask & !1u32) == 0 && !fi.used_rgb32_handles.contains(h) {
                let p = format!("%tbo{n}_");
                let (_, off_var, is3_var) = get_handle_vars(h, true, &p, &hoisted, &mut out);
                out.push(format!("  {p}oob = icmp ugt i32 {idx}, 134217728"));
                out.push(format!("  {p}cl = select i1 {p}oob, i32 134217728, i32 {idx}"));
                out.push(format!("  {p}st = select i1 {is3_var}, i32 3, i32 1"));
                out.push(format!("  {p}m = mul i32 {p}cl, {p}st"));
                out.push(format!("  {p}i = add i32 {p}m, {off_var}"));
                out.push(format!(
                    "  {res} = call {rty} @dx.op.bufferLoad.{suf}(i32 68, %dx.types.Handle {h}, i32 {p}i, i32 {off2})"
                ));
                n += 1;
                i += 1;
                continue;
            }

            struct RunItem<'a> {
                is_load: bool,
                res: &'a str,
                idx: &'a str,
                off2: &'a str,
                emask: u32,
                line: &'a str,
            }
            let mut items: Vec<RunItem<'_>> = vec![RunItem {
                is_load: true,
                res,
                idx,
                off2,
                emask,
                line: "",
            }];
            let mut run_load_res: HashSet<&str> = HashSet::from([res]);
            let mut run_ext_defs: HashSet<&str> = HashSet::new();
            let mut last_load_j = i;
            let mut last_load_items = 1usize;

            for (j, &jl) in lines.iter().enumerate().take(fi.end + 1).skip(i + 1) {
                if jl.is_empty() || jl == "}" || is_typed_block_label(jl).is_some() {
                    break;
                }
                if jl.starts_with("  br ")
                    || jl.starts_with("  ret ")
                    || jl.starts_with("  switch ")
                    || jl.starts_with("  unreachable")
                {
                    break;
                }
                if jl.contains("extractvalue")
                    && let Some((edst, esrc, _)) = parse_extract_resret(jl)
                {
                    if run_load_res.contains(esrc) {
                        items.push(RunItem {
                            is_load: false,
                            res: "",
                            idx: "",
                            off2: "",
                            emask: 0,
                            line: jl,
                        });
                        run_ext_defs.insert(edst);
                        continue;
                    }
                    break;
                }
                if jl.contains("bufferLoad.")
                    && let Some(m2) = parse_load32(jl)
                    && m2.handle == h
                    && m2.suf == suf
                {
                    let em2 = fi.load_ext_mask.get(m2.res).copied().unwrap_or(0x1f);
                    if (em2 & !1u32) == 0 {
                        break;
                    }
                    if run_ext_defs.contains(m2.idx) || run_ext_defs.contains(m2.off2) {
                        break;
                    }
                    items.push(RunItem {
                        is_load: true,
                        res: m2.res,
                        idx: m2.idx,
                        off2: m2.off2,
                        emask: em2,
                        line: "",
                    });
                    run_load_res.insert(m2.res);
                    last_load_j = j;
                    last_load_items = items.len();
                    continue;
                }
                break;
            }
            items.truncate(last_load_items);
            let load_indices: Vec<usize> = items
                .iter()
                .enumerate()
                .filter_map(|(q, it)| if it.is_load { Some(q) } else { None })
                .collect();
            let k_cnt = load_indices.len();

            let p = format!("%tbo{n}_");
            let b = format!("tbo{n}_");
            let (w_var, off_var, is3_var) = get_handle_vars(h, true, &p, &hoisted, &mut out);
            out.push(format!("  br i1 {is3_var}, label %{b}rgb, label %{b}norm"));
            out.push(format!("{b}norm:"));
            for (r, &li) in load_indices.iter().enumerate() {
                let it = &items[li];
                let lp = format!("{p}{r}_");
                out.push(format!("  {lp}oob = icmp ugt i32 {}, 134217728", it.idx));
                out.push(format!("  {lp}cl = select i1 {lp}oob, i32 134217728, i32 {}", it.idx));
                out.push(format!("  {lp}in = add i32 {lp}cl, {off_var}"));
                out.push(format!(
                    "  {lp}rn = call {rty} @dx.op.bufferLoad.{suf}(i32 68, %dx.types.Handle {h}, i32 {lp}in, i32 {})",
                    it.off2
                ));
            }
            out.push(format!("  br label %{b}m"));
            out.push(format!("{b}rgb:"));
            out.push(format!(
                "  {p}meta = call {rty} @dx.op.bufferLoad.{suf}(i32 68, %dx.types.Handle {h}, i32 0, i32 undef)"
            ));
            out.push(format!("  {p}mg = extractvalue {rty} {p}meta, 1"));
            out.push(format!("  {p}mb = extractvalue {rty} {p}meta, 2"));
            out.push(format!("  {p}ma = extractvalue {rty} {p}meta, 3"));
            out.push(format!("  {p}b0 = {cmp_nz} {el} {p}mg, {zero}"));
            out.push(format!("  {p}b1 = {cmp_nz} {el} {p}mb, {zero}"));
            out.push(format!("  {p}p16 = {cmp_nz} {el} {p}ma, {zero}"));
            out.push(format!("  {p}o0 = zext i1 {p}b0 to i32"));
            out.push(format!("  {p}o1 = zext i1 {p}b1 to i32"));
            out.push(format!("  {p}o1s = shl i32 {p}o1, 1"));
            out.push(format!("  {p}roff = or i32 {p}o0, {p}o1s"));
            out.push(format!("  {p}rpad = select i1 {p}p16, i32 16, i32 0"));
            out.push(format!("  {p}rend = sub i32 {w_var}, {p}rpad"));
            for (r, &li) in load_indices.iter().enumerate() {
                let it = &items[li];
                let lp = format!("{p}{r}_");
                let need_c1 = (it.emask & 2) != 0;
                let need_c2 = (it.emask & 4) != 0;
                let need_st = (it.emask & 16) != 0;
                out.push(format!("  {lp}roob = icmp ugt i32 {}, 134217728", it.idx));
                out.push(format!("  {lp}rcl = select i1 {lp}roob, i32 134217728, i32 {}", it.idx));
                out.push(format!("  {lp}x3 = mul i32 {lp}rcl, 3"));
                out.push(format!("  {lp}i0 = add i32 {lp}x3, {p}roff"));
                out.push(format!("  {lp}inb = icmp ult i32 {lp}i0, {p}rend"));
                out.push(format!("  {lp}s0 = select i1 {lp}inb, i32 {lp}i0, i32 {w_var}"));
                if need_c1 {
                    out.push(format!("  {lp}i1 = add i32 {lp}i0, 1"));
                    out.push(format!("  {lp}s1 = select i1 {lp}inb, i32 {lp}i1, i32 {w_var}"));
                }
                if need_c2 {
                    out.push(format!("  {lp}i2 = add i32 {lp}i0, 2"));
                    out.push(format!("  {lp}s2 = select i1 {lp}inb, i32 {lp}i2, i32 {w_var}"));
                }
                out.push(format!(
                    "  {lp}r0 = call {rty} @dx.op.bufferLoad.{suf}(i32 68, %dx.types.Handle {h}, i32 {lp}s0, i32 undef)"
                ));
                if need_c1 {
                    out.push(format!(
                        "  {lp}r1 = call {rty} @dx.op.bufferLoad.{suf}(i32 68, %dx.types.Handle {h}, i32 {lp}s1, i32 undef)"
                    ));
                }
                if need_c2 {
                    out.push(format!(
                        "  {lp}r2 = call {rty} @dx.op.bufferLoad.{suf}(i32 68, %dx.types.Handle {h}, i32 {lp}s2, i32 undef)"
                    ));
                }
                out.push(format!("  {lp}c0r = extractvalue {rty} {lp}r0, 0"));
                out.push(format!("  {lp}c0 = select i1 {lp}inb, {el} {lp}c0r, {el} {zero}"));
                if need_c1 {
                    out.push(format!("  {lp}c1r = extractvalue {rty} {lp}r1, 0"));
                    out.push(format!("  {lp}c1 = select i1 {lp}inb, {el} {lp}c1r, {el} {zero}"));
                }
                if need_c2 {
                    out.push(format!("  {lp}c2r = extractvalue {rty} {lp}r2, 0"));
                    out.push(format!("  {lp}c2 = select i1 {lp}inb, {el} {lp}c2r, {el} {zero}"));
                }
                if need_st {
                    out.push(format!("  {lp}st = extractvalue {rty} {lp}r0, 4"));
                }
                out.push(format!(
                    "  {lp}v0 = insertvalue {rty} undef, {el} {lp}c0, 0"
                ));
                let mut cur = format!("{lp}v0");
                if need_c1 {
                    out.push(format!(
                        "  {lp}v1 = insertvalue {rty} {cur}, {el} {lp}c1, 1"
                    ));
                    cur = format!("{lp}v1");
                }
                if need_c2 {
                    out.push(format!(
                        "  {lp}v2 = insertvalue {rty} {cur}, {el} {lp}c2, 2"
                    ));
                    cur = format!("{lp}v2");
                }
                out.push(format!("  {lp}v3 = insertvalue {rty} {cur}, {el} {one}, 3"));
                let st_val = if need_st {
                    format!("{lp}st")
                } else {
                    "0".to_string()
                };
                out.push(format!(
                    "  {lp}v4 = insertvalue {rty} {lp}v3, i32 {st_val}, 4"
                ));
            }
            out.push(format!("  br label %{b}m"));
            out.push(format!("{b}m:"));
            if k_cnt == 1 {
                out.push(format!(
                    "  {res} = phi {rty} [ {p}0_rn, %{b}norm ], [ {p}0_v4, %{b}rgb ]"
                ));
            } else {
                for r in 0..k_cnt {
                    let lp = format!("{p}{r}_");
                    out.push(format!(
                        "  {lp}m = phi {rty} [ {lp}rn, %{b}norm ], [ {lp}v4, %{b}rgb ]"
                    ));
                }
                let mut r = 0usize;
                for it in &items {
                    if it.is_load {
                        let lp = format!("{p}{r}_");
                        r += 1;
                        out.push(format!("  {lp}id = extractvalue {rty} {lp}m, 0"));
                        out.push(format!(
                            "  {} = insertvalue {rty} {lp}m, {el} {lp}id, 0",
                            it.res
                        ));
                    } else {
                        out.push(it.line.to_string());
                    }
                }
            }
            last_block.insert(cur_orig.clone(), format!("{b}m"));
            n += k_cnt as i32;
            i = last_load_j + 1;
            continue;
        }

        if l.contains("bufferStore.")
            && let Some(m32) = parse_store32(l)
        {
            let (suf, h, idx, off2, v, mask) =
                (m32.suf, m32.handle, m32.idx, m32.off2, m32.v, m32.mask);
            let el = if suf == "f32" { "float" } else { "i32" };
            let p = format!("%tbo{n}_");
            let (_, off_var, is3_var) = get_handle_vars(h, true, &p, &hoisted, &mut out);
            if mask == 1 {
                out.push(format!("  {p}oob = icmp ugt i32 {idx}, 134217728"));
                out.push(format!("  {p}cl = select i1 {p}oob, i32 134217728, i32 {idx}"));
                out.push(format!("  {p}st = select i1 {is3_var}, i32 3, i32 1"));
                out.push(format!("  {p}m = mul i32 {p}cl, {p}st"));
                out.push(format!("  {p}i = add i32 {p}m, {off_var}"));
                out.push(format!(
                    "  call void @dx.op.bufferStore.{suf}(i32 69, %dx.types.Handle {h}, i32 {p}i, i32 {off2}, {el} {}, {el} {}, {el} {}, {el} {}, i8 1)",
                    v[0], v[1], v[2], v[3]
                ));
                n += 1;
                i += 1;
                continue;
            }
            let b = format!("tbo{n}_");
            out.push(format!("  br i1 {is3_var}, label %{b}rgb, label %{b}norm"));
            out.push(format!("{b}norm:"));
            out.push(format!("  {p}noob = icmp ugt i32 {idx}, 134217728"));
            out.push(format!("  {p}ncl = select i1 {p}noob, i32 134217728, i32 {idx}"));
            out.push(format!("  {p}in = add i32 {p}ncl, {off_var}"));
            out.push(format!(
                "  call void @dx.op.bufferStore.{suf}(i32 69, %dx.types.Handle {h}, i32 {p}in, i32 {off2}, {el} {}, {el} {}, {el} {}, {el} {}, i8 {mask})",
                v[0], v[1], v[2], v[3]
            ));
            out.push(format!("  br label %{b}m"));
            out.push(format!("{b}rgb:"));
            out.push(format!("  {p}roob = icmp ugt i32 {idx}, 134217728"));
            out.push(format!("  {p}rcl = select i1 {p}roob, i32 134217728, i32 {idx}"));
            out.push(format!("  {p}x3 = mul i32 {p}rcl, 3"));
            out.push(format!("  {p}i0 = add i32 {p}x3, {off_var}"));
            for (c, &vc) in v.iter().enumerate().take(3) {
                if (mask & (1 << c)) == 0 {
                    continue;
                }
                let ic = if c == 0 {
                    format!("{p}i0")
                } else {
                    let ic_s = format!("{p}i{c}");
                    out.push(format!("  {ic_s} = add i32 {p}i0, {c}"));
                    ic_s
                };
                out.push(format!(
                    "  call void @dx.op.bufferStore.{suf}(i32 69, %dx.types.Handle {h}, i32 {ic}, i32 undef, {el} {vc}, {el} undef, {el} undef, {el} undef, i8 1)"
                ));
            }
            out.push(format!("  br label %{b}m"));
            out.push(format!("{b}m:"));
            last_block.insert(cur_orig.clone(), format!("{b}m"));
            n += 1;
            i += 1;
            continue;
        }

        let mut at = op_end;
        if op_name == "atomicBinOp" {
            let Some(comma_rel) = l.get(at..).and_then(|r| r.find(", ")) else {
                let preview: String = l.chars().take(200).collect();
                return Err(format!("unexpected typed buffer access: {preview}"));
            };
            at += comma_rel + 2;
        }
        if !l.get(at..).is_some_and(|r| r.starts_with("i32 ")) {
            let preview: String = l.chars().take(200).collect();
            return Err(format!("unexpected typed buffer access: {preview}"));
        }
        let Some(end_rel) = l.get(at..).and_then(|r| r.find([',', ')'])) else {
            let preview: String = l.chars().take(200).collect();
            return Err(format!("unexpected typed buffer access: {preview}"));
        };
        let end = at + end_rel;
        let idx = &l[at + 4..end];
        let p = format!("%tbo{n}_");
        let (_, off_var, _) = get_handle_vars(op_handle, false, &p, &hoisted, &mut out);
        out.push(format!("  {p}oob = icmp ugt i32 {idx}, 134217728"));
        out.push(format!("  {p}cl = select i1 {p}oob, i32 134217728, i32 {idx}"));
        out.push(format!("  {p}i = add i32 {p}cl, {off_var}"));
        out.push(format!("{}{p}i{}", &l[..at + 4], &l[end..]));
        n += 1;
        i += 1;
    }

    flush_fn_phis(&mut out, fn_out_start, &mut last_block);
    if std::env::var_os("D3D12MTL_TBO_DEBUG").is_some() {
        eprintln!(
            "tbo: {} lines, {} range kinds, {} funcs, {} hoisted, {} rewritten",
            lines.len(),
            range_kind.len(),
            funcs.len(),
            hid,
            n
        );
    }
    if n == 0 {
        return Ok((0, None));
    }

    let mut attr_ro = String::new();
    for l in &out {
        if l.starts_with("declare ")
            && l.contains("@dx.op.")
            && let Some(a) = parse_declare_attr(l, &["bufferLoad", "getDimensions", "textureLoad"])
        {
            attr_ro.push_str(a);
            break;
        }
    }

    let mut text = String::with_capacity(ir.len() + (n as usize) * 256);
    for l in &out {
        text.push_str(l);
        text.push('\n');
    }
    if !text.contains("%dx.types.Dimensions = type") {
        let Some(t) = text.find("%dx.types.Handle = type") else {
            return Err("no %dx.types.Handle type".to_string());
        };
        text.insert_str(t, "%dx.types.Dimensions = type { i32, i32, i32, i32 }\n");
    }
    if !text.contains("declare %dx.types.Dimensions @dx.op.getDimensions(") {
        let Some(d) = text.find("\ndeclare ") else {
            return Err("no declarations in the module".to_string());
        };
        let suffix = if attr_ro.is_empty() {
            String::new()
        } else {
            format!(" {attr_ro}")
        };
        text.insert_str(
            d + 1,
            &format!("declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32){suffix}\n"),
        );
    }
    Ok((n, Some(text)))
}
