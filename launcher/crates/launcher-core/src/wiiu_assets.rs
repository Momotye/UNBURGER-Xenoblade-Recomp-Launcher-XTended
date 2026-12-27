// SPDX-License-Identifier: GPL-3.0-or-later
//! Pure-Rust extractor for Xenoblade Chronicles X (Wii U) classic GamePad assets.
//!
//! Reads the user's own decrypted Wii U dump (`content/menu.cpk`, with optional checks for
//! `content/snd.cpk` and `content/bdat.cpk`), extracts the GamePad (`drc_*.bmn`) layout files,
//! US bitmap fonts, and minimap metadata into `<install_root>/second_screen_assets/wiiu/`, and
//! writes a small `manifest.json` so the launcher and runtime can verify readiness.
//!
//! No copyrighted assets are bundled in the launcher or repository.

use std::fs::{self, File};
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};

use serde::{Deserialize, Serialize};

/// Relative destination directory under the recompiled game install root.
pub const ASSETS_SUBDIR: &str = "second_screen_assets/wiiu";
/// Manifest file written after a successful extraction.
pub const MANIFEST_FILE: &str = "manifest.json";

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct WiiUAssetManifest {
    pub version: u32,
    pub source_region: String,
    pub menu_cpk_size: u64,
    pub has_sound_bank: bool,
    pub has_bdat_cpk: bool,
    pub bmn_files: Vec<String>,
    pub font_files: Vec<String>,
    pub map_tile_count: usize,
    pub extracted_bytes: u64,
    pub warnings: Vec<String>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct WiiUAssetStatus {
    pub output_dir: PathBuf,
    pub extracted: bool,
    pub manifest: Option<WiiUAssetManifest>,
}

/// Destination folder for extracted classic Wii U assets inside an installation root.
pub fn output_dir_for_install_root(install_root: &Path) -> PathBuf {
    install_root.join("second_screen_assets").join("wiiu")
}

/// Read the current extraction status for `install_root`.
pub fn status_for_install_root(install_root: &Path) -> WiiUAssetStatus {
    let output_dir = output_dir_for_install_root(install_root);
    let manifest_path = output_dir.join(MANIFEST_FILE);
    let manifest = fs::read_to_string(&manifest_path)
        .ok()
        .and_then(|s| serde_json::from_str::<WiiUAssetManifest>(&s).ok());
    let extracted = manifest
        .as_ref()
        .map(|m| !m.bmn_files.is_empty())
        .unwrap_or(false);
    WiiUAssetStatus {
        output_dir,
        extracted,
        manifest,
    }
}

/// Locate the decrypted Wii U `content/` directory containing `menu.cpk`.
///
/// Accepts:
/// - the `content/` folder directly,
/// - the decrypted game root (e.g. `GM00050000101C4D00000000000100/`),
/// - or a parent directory containing `decrypted/GM...` (up to depth 2).
pub fn locate_content_dir(user_path: &Path) -> Result<PathBuf, String> {
    if !user_path.exists() {
        return Err(format!("Path does not exist: {}", user_path.display()));
    }
    if user_path.is_file() {
        if user_path
            .file_name()
            .and_then(|n| n.to_str())
            .map(|n| n.eq_ignore_ascii_case("menu.cpk"))
            .unwrap_or(false)
        {
            if let Some(parent) = user_path.parent() {
                return Ok(parent.to_path_buf());
            }
        }
        return Err(
            "Please select your decrypted Wii U game folder (containing content/menu.cpk)."
                .to_string(),
        );
    }

    let direct = user_path.to_path_buf();
    if direct.join("menu.cpk").is_file() {
        return Ok(direct);
    }
    let content = user_path.join("content");
    if content.join("menu.cpk").is_file() {
        return Ok(content);
    }

    // Search up to 2 levels down (handles selecting the parent `decrypted/` or dump folder).
    if let Ok(entries) = fs::read_dir(user_path) {
        let mut children: Vec<PathBuf> = entries.flatten().map(|e| e.path()).collect();
        children.sort();
        for child in &children {
            if !child.is_dir() {
                continue;
            }
            if child.join("menu.cpk").is_file() {
                return Ok(child.clone());
            }
            let c2 = child.join("content");
            if c2.join("menu.cpk").is_file() {
                return Ok(c2);
            }
        }
        for child in &children {
            if !child.is_dir() {
                continue;
            }
            if let Ok(sub) = fs::read_dir(child) {
                let mut subs: Vec<PathBuf> = sub.flatten().map(|e| e.path()).collect();
                subs.sort();
                for sc in subs {
                    if !sc.is_dir() {
                        continue;
                    }
                    if sc.join("menu.cpk").is_file() {
                        return Ok(sc);
                    }
                    let c3 = sc.join("content");
                    if c3.join("menu.cpk").is_file() {
                        return Ok(c3);
                    }
                }
            }
        }
    }

    Err(format!(
        "Could not find content/menu.cpk under {}. Make sure you selected a decrypted Wii U Xenoblade Chronicles X dump (not an encrypted .wux archive).",
        user_path.display()
    ))
}

/// Extract classic Wii U GamePad layouts, fonts, and minimap metadata from a decrypted dump.
pub fn extract_classic_assets(
    dump_path: &Path,
    install_root: &Path,
) -> Result<WiiUAssetManifest, String> {
    let content_dir = locate_content_dir(dump_path)?;
    let menu_cpk = content_dir.join("menu.cpk");
    let snd_cpk = content_dir.join("snd.cpk");
    let bdat_cpk = content_dir.join("bdat.cpk");

    let menu_cpk_size = fs::metadata(&menu_cpk)
        .map_err(|e| format!("Failed to stat {}: {e}", menu_cpk.display()))?
        .len();

    let mut file = File::open(&menu_cpk)
        .map_err(|e| format!("Failed to open {}: {e}", menu_cpk.display()))?;

    let cpk_rows = read_utf_table(&mut file, 0)?;
    let hdr = cpk_rows
        .first()
        .ok_or_else(|| "CPK header table is empty".to_string())?;
    let toc_offset = hdr
        .get_u64("TocOffset")
        .ok_or_else(|| "CPK header missing TocOffset".to_string())?;
    let content_offset = hdr.get_u64("ContentOffset").unwrap_or(toc_offset);
    // Verified on real Xenoblade X Wii U menu.cpk: FileOffset is relative to min(TocOffset, ContentOffset) = 0x800.
    let base_offset = toc_offset.min(content_offset);

    let toc_rows = read_utf_table(&mut file, toc_offset)?;
    let out_dir = output_dir_for_install_root(install_root);
    fs::create_dir_all(&out_dir)
        .map_err(|e| format!("Failed to create {}: {e}", out_dir.display()))?;

    let mut bmn_files = Vec::new();
    let mut font_files = Vec::new();
    let mut map_tile_count = 0usize;
    let mut extracted_bytes = 0u64;
    let mut warnings = Vec::new();
    let mut saw_us = false;
    let mut saw_jp_only = true;

    for row in &toc_rows {
        let dir_name = row.get_str("DirName").unwrap_or("");
        let file_name = row.get_str("FileName").unwrap_or("");
        if file_name.is_empty() {
            continue;
        }
        let rel = if dir_name.is_empty() {
            file_name.to_string()
        } else {
            format!("{dir_name}/{file_name}")
        };
        let lower = rel.to_ascii_lowercase();

        if lower.starts_with("bmn/us/") || lower.starts_with("font/us/") {
            saw_us = true;
            saw_jp_only = false;
        }
        if lower.starts_with("bmn/fr/")
            || lower.starts_with("bmn/ge/")
            || lower.starts_with("bmn/it/")
            || lower.starts_with("bmn/sp/")
        {
            saw_jp_only = false;
        }

        if lower.contains("minimap") || lower.starts_with("tex/minimap/") {
            map_tile_count += 1;
        }

        let is_drc_bmn = lower.contains("drc")
            && lower.ends_with(".bmn")
            && !lower.starts_with("bmn/fr/")
            && !lower.starts_with("bmn/ge/")
            && !lower.starts_with("bmn/it/")
            && !lower.starts_with("bmn/sp/");
        let is_us_font = lower.starts_with("font/us/") && lower.ends_with(".fnt");
        let is_minimap_info = lower == "binary/minimap_info.cbin";

        if !(is_drc_bmn || is_us_font || is_minimap_info) {
            continue;
        }

        let Some(file_off) = row.get_u64("FileOffset") else {
            continue;
        };
        let Some(file_sz) = row.get_u64("FileSize") else {
            continue;
        };
        let Some(safe_rel) = sanitize_rel_path(&rel) else {
            warnings.push(format!("Skipped unsafe path in CPK: {rel}"));
            continue;
        };

        if file_sz > 256 * 1024 * 1024 {
            return Err(format!("CPK entry {rel} has unexpected size ({file_sz} bytes)"));
        }
        let mut buf = vec![0u8; file_sz as usize];
        file.seek(SeekFrom::Start(base_offset.saturating_add(file_off)))
            .map_err(|e| format!("Seek failed for {rel}: {e}"))?;
        file.read_exact(&mut buf)
            .map_err(|e| format!("Read failed for {rel}: {e}"))?;

        if is_drc_bmn && !buf.starts_with(b"BMN ") {
            warnings.push(format!("Unexpected non-BMN header in {rel}"));
        }

        let dest = out_dir.join(&safe_rel);
        if let Some(parent) = dest.parent() {
            fs::create_dir_all(parent)
                .map_err(|e| format!("Failed to create {}: {e}", parent.display()))?;
        }
        let mut out_file =
            File::create(&dest).map_err(|e| format!("Failed to write {}: {e}", dest.display()))?;
        out_file
            .write_all(&buf)
            .map_err(|e| format!("Write failed for {}: {e}", dest.display()))?;

        extracted_bytes += buf.len() as u64;
        if is_drc_bmn {
            bmn_files.push(rel);
        } else if is_us_font {
            font_files.push(rel);
        }
    }

    bmn_files.sort();
    font_files.sort();

    if bmn_files.is_empty() {
        return Err(
            "No Wii U GamePad (drc_*.bmn) layouts were found inside menu.cpk.".to_string(),
        );
    }

    let source_region = if saw_us {
        "USA/EUR".to_string()
    } else if saw_jp_only {
        "JPN".to_string()
    } else {
        "Unknown".to_string()
    };

    let has_sound_bank = snd_cpk.is_file() && cpk_contains(&snd_cpk, "se/common.acb");
    let has_bdat_cpk = bdat_cpk.is_file();

    let manifest = WiiUAssetManifest {
        version: 1,
        source_region,
        menu_cpk_size,
        has_sound_bank,
        has_bdat_cpk,
        bmn_files,
        font_files,
        map_tile_count,
        extracted_bytes,
        warnings,
    };

    let manifest_json = serde_json::to_string_pretty(&manifest)
        .map_err(|e| format!("Failed to serialize manifest: {e}"))?;
    fs::write(out_dir.join(MANIFEST_FILE), manifest_json)
        .map_err(|e| format!("Failed to write {MANIFEST_FILE}: {e}"))?;

    Ok(manifest)
}

fn sanitize_rel_path(rel: &str) -> Option<PathBuf> {
    let mut out = PathBuf::new();
    for part in rel.split(['/', '\\']) {
        if part.is_empty() || part == "." {
            continue;
        }
        if part == ".." || part.contains(':') {
            return None;
        }
        out.push(part);
    }
    if out.as_os_str().is_empty() {
        None
    } else {
        Some(out)
    }
}

fn cpk_contains(cpk_path: &Path, target: &str) -> bool {
    let Ok(mut f) = File::open(cpk_path) else {
        return false;
    };
    let Ok(hdr_rows) = read_utf_table(&mut f, 0) else {
        return false;
    };
    let Some(toc_off) = hdr_rows.first().and_then(|r| r.get_u64("TocOffset")) else {
        return false;
    };
    let Ok(rows) = read_utf_table(&mut f, toc_off) else {
        return false;
    };
    let want = target.to_ascii_lowercase();
    rows.iter().any(|r| {
        let dn = r.get_str("DirName").unwrap_or("");
        let fnm = r.get_str("FileName").unwrap_or("");
        let full = if dn.is_empty() {
            fnm.to_ascii_lowercase()
        } else {
            format!("{}/{}", dn.to_ascii_lowercase(), fnm.to_ascii_lowercase())
        };
        full == want
    })
}

// ---- Minimal CRIWARE @UTF / CPK reader ---------------------------------------------------------

#[derive(Debug, Clone)]
enum UtfVal {
    U64(u64),
    Str(String),
    None,
}

#[derive(Debug, Clone)]
struct UtfRow {
    fields: Vec<(String, UtfVal)>,
}

impl UtfRow {
    fn get_u64(&self, name: &str) -> Option<u64> {
        self.fields.iter().find_map(|(k, v)| match (k == name, v) {
            (true, UtfVal::U64(n)) => Some(*n),
            _ => None,
        })
    }

    fn get_str(&self, name: &str) -> Option<&str> {
        self.fields.iter().find_map(|(k, v)| match (k == name, v) {
            (true, UtfVal::Str(s)) => Some(s.as_str()),
            _ => None,
        })
    }
}

fn read_be_u16(b: &[u8], off: usize) -> Result<u16, String> {
    let slice = b
        .get(off..off + 2)
        .ok_or_else(|| "Truncated @UTF u16".to_string())?;
    Ok(u16::from_be_bytes([slice[0], slice[1]]))
}

fn read_be_u32(b: &[u8], off: usize) -> Result<u32, String> {
    let slice = b
        .get(off..off + 4)
        .ok_or_else(|| "Truncated @UTF u32".to_string())?;
    Ok(u32::from_be_bytes([slice[0], slice[1], slice[2], slice[3]]))
}

fn read_be_u64(b: &[u8], off: usize) -> Result<u64, String> {
    let slice = b
        .get(off..off + 8)
        .ok_or_else(|| "Truncated @UTF u64".to_string())?;
    Ok(u64::from_be_bytes([
        slice[0], slice[1], slice[2], slice[3], slice[4], slice[5], slice[6], slice[7],
    ]))
}

fn type_size(typ: u8) -> Result<usize, String> {
    match typ {
        0 | 1 => Ok(1),
        2 | 3 => Ok(2),
        4 | 5 | 8 | 10 => Ok(4),
        6 | 7 | 9 | 11 => Ok(8),
        _ => Err(format!("Unsupported @UTF column type {typ}")),
    }
}

fn read_utf_cstr(data: &[u8], str_off: usize, rel: usize) -> Result<String, String> {
    let start = str_off
        .checked_add(rel)
        .ok_or_else(|| "@UTF string offset overflow".to_string())?;
    if start >= data.len() {
        return Err("@UTF string offset out of bounds".to_string());
    }
    let end = data[start..]
        .iter()
        .position(|&c| c == 0)
        .map(|i| start + i)
        .unwrap_or(data.len());
    Ok(String::from_utf8_lossy(&data[start..end]).into_owned())
}

fn read_utf_val(data: &[u8], off: usize, str_off: usize, typ: u8) -> Result<UtfVal, String> {
    match typ {
        0 | 1 => Ok(UtfVal::U64(*data.get(off).ok_or("Truncated @UTF u8")? as u64)),
        2 | 3 => Ok(UtfVal::U64(read_be_u16(data, off)? as u64)),
        4 | 5 => Ok(UtfVal::U64(read_be_u32(data, off)? as u64)),
        6 | 7 => Ok(UtfVal::U64(read_be_u64(data, off)?)),
        8 => Ok(UtfVal::U64(read_be_u32(data, off)? as u64)),
        9 | 11 => Ok(UtfVal::U64(read_be_u64(data, off)?)),
        10 => {
            let rel = read_be_u32(data, off)? as usize;
            Ok(UtfVal::Str(read_utf_cstr(data, str_off, rel)?))
        }
        _ => Err(format!("Unsupported @UTF column type {typ}")),
    }
}

fn read_utf_table(file: &mut File, offset: u64) -> Result<Vec<UtfRow>, String> {
    file.seek(SeekFrom::Start(offset))
        .map_err(|e| format!("CPK seek failed at {offset:#x}: {e}"))?;
    let mut hdr = [0u8; 24];
    file.read_exact(&mut hdr)
        .map_err(|e| format!("CPK header read failed at {offset:#x}: {e}"))?;

    if &hdr[16..20] != b"@UTF" {
        return Err(format!(
            "Expected @UTF table at {offset:#x} (file may not be a valid decrypted Wii U CPK)"
        ));
    }
    let utf_size = u32::from_be_bytes([hdr[20], hdr[21], hdr[22], hdr[23]]) as usize;
    if utf_size < 24 || utf_size > 64 * 1024 * 1024 {
        return Err(format!("Invalid @UTF table size: {utf_size}"));
    }

    let mut data = vec![0u8; utf_size];
    file.read_exact(&mut data)
        .map_err(|e| format!("Failed to read @UTF payload at {offset:#x}: {e}"))?;

    let rows_off = read_be_u32(&data, 0)? as usize;
    let str_off = read_be_u32(&data, 4)? as usize;
    let num_cols = read_be_u16(&data, 16)? as usize;
    let row_len = read_be_u16(&data, 18)? as usize;
    let num_rows = read_be_u32(&data, 20)? as usize;

    struct ColSpec {
        name: String,
        storage: u8,
        typ: u8,
        const_val: UtfVal,
    }

    let mut cols = Vec::with_capacity(num_cols);
    let mut pos = 24usize;
    for _ in 0..num_cols {
        let flag = *data.get(pos).ok_or("Truncated @UTF column flag")?;
        pos += 1;
        let name_rel = read_be_u32(&data, pos)? as usize;
        pos += 4;
        let name = read_utf_cstr(&data, str_off, name_rel)?;
        let storage = flag & 0xF0;
        let typ = flag & 0x0F;
        let const_val = if storage == 0x30 {
            let v = read_utf_val(&data, pos, str_off, typ)?;
            pos += type_size(typ)?;
            v
        } else {
            UtfVal::None
        };
        cols.push(ColSpec {
            name,
            storage,
            typ,
            const_val,
        });
    }

    let mut rows = Vec::with_capacity(num_rows);
    for r in 0..num_rows {
        let mut rp = rows_off
            .checked_add(r.checked_mul(row_len).ok_or("@UTF row offset overflow")?)
            .ok_or("@UTF row offset overflow")?;
        let mut fields = Vec::with_capacity(cols.len());
        for col in &cols {
            let val = match col.storage {
                0x50 => {
                    let v = read_utf_val(&data, rp, str_off, col.typ)?;
                    rp += type_size(col.typ)?;
                    v
                }
                0x30 => col.const_val.clone(),
                _ => UtfVal::None,
            };
            fields.push((col.name.clone(), val));
        }
        rows.push(UtfRow { fields });
    }
    Ok(rows)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn build_utf_section(
        strings: &[&str],
        cols: &[(u8, u32, Option<u64>)], // (flag, name_str_off, const_u32_or_u64)
        row_len: u16,
        rows_bytes: &[u8],
        num_rows: u32,
    ) -> Vec<u8> {
        let mut str_pool = Vec::new();
        for s in strings {
            str_pool.extend_from_slice(s.as_bytes());
            str_pool.push(0);
        }
        let mut col_bytes = Vec::new();
        for &(flag, name_off, const_v) in cols {
            col_bytes.push(flag);
            col_bytes.extend_from_slice(&name_off.to_be_bytes());
            if (flag & 0xF0) == 0x30 {
                let typ = flag & 0x0F;
                if let Some(v) = const_v {
                    match typ {
                        4 | 5 | 10 => col_bytes.extend_from_slice(&(v as u32).to_be_bytes()),
                        6 | 7 => col_bytes.extend_from_slice(&v.to_be_bytes()),
                        _ => {}
                    }
                }
            }
        }
        let rows_off = (24 + col_bytes.len()) as u32;
        let str_off = rows_off + rows_bytes.len() as u32;
        let data_off = str_off + str_pool.len() as u32;

        let mut payload = Vec::new();
        payload.extend_from_slice(&rows_off.to_be_bytes());
        payload.extend_from_slice(&str_off.to_be_bytes());
        payload.extend_from_slice(&data_off.to_be_bytes());
        payload.extend_from_slice(&0u32.to_be_bytes()); // table name offset
        payload.extend_from_slice(&(cols.len() as u16).to_be_bytes());
        payload.extend_from_slice(&row_len.to_be_bytes());
        payload.extend_from_slice(&num_rows.to_be_bytes());
        payload.extend_from_slice(&col_bytes);
        payload.extend_from_slice(rows_bytes);
        payload.extend_from_slice(&str_pool);

        let mut out = Vec::new();
        out.extend_from_slice(b"CPK \x00\x00\x00\x00");
        out.extend_from_slice(&(payload.len() as u32).to_be_bytes());
        out.extend_from_slice(&0u32.to_be_bytes());
        out.extend_from_slice(b"@UTF");
        out.extend_from_slice(&(payload.len() as u32).to_be_bytes());
        out.extend_from_slice(&payload);
        out
    }

    #[test]
    fn sanitize_rejects_traversal() {
        assert_eq!(sanitize_rel_path("../secret.bin"), None);
        assert_eq!(sanitize_rel_path("C:/foo/bar"), None);
        assert_eq!(
            sanitize_rel_path("bmn/us/drc_segmentmap_00.bmn"),
            Some(PathBuf::from("bmn").join("us").join("drc_segmentmap_00.bmn"))
        );
    }

    #[test]
    fn extract_synthetic_menu_cpk_writes_bmn_and_manifest() {
        let tmp = std::env::temp_dir().join(format!(
            "xcx_wiiu_extract_test_{}",
            std::process::id()
        ));
        let _ = fs::remove_dir_all(&tmp);
        let content_dir = tmp.join("dump").join("content");
        let install_root = tmp.join("install");
        fs::create_dir_all(&content_dir).unwrap();

        let bmn_payload = b"BMN \x00\x00\x00\x50test_layout_data";
        let font_payload = b"FONT_DATA_US";
        let toc_off = 0x800u64;
        let content_off = 0x1000u64;
        // Relative to base_off = min(toc_off, content_off) = 0x800
        let bmn_rel_off = 0x400u64; // abs 0xc00
        let font_rel_off = 0x500u64; // abs 0xd00

        // CPK header table at 0x0
        let hdr_utf = build_utf_section(
            &["CpkHeader", "TocOffset", "ContentOffset"],
            &[
                (0x36, 10, Some(toc_off)),
                (0x36, 20, Some(content_off)),
            ],
            0,
            &[],
            1,
        );
        // TOC table at 0x800
        // strings: "CpkTocInfo\0" (0), "DirName\0" (11), "FileName\0" (19), "FileSize\0" (28), "FileOffset\0" (37),
        //          "bmn/us\0" (48), "drc_test.bmn\0" (55), "font/us\0" (68), "normal.fnt\0" (76)
        let mut rows = Vec::new();
        // row 0
        rows.extend_from_slice(&48u32.to_be_bytes());
        rows.extend_from_slice(&55u32.to_be_bytes());
        rows.extend_from_slice(&(bmn_payload.len() as u32).to_be_bytes());
        rows.extend_from_slice(&bmn_rel_off.to_be_bytes());
        // row 1
        rows.extend_from_slice(&68u32.to_be_bytes());
        rows.extend_from_slice(&76u32.to_be_bytes());
        rows.extend_from_slice(&(font_payload.len() as u32).to_be_bytes());
        rows.extend_from_slice(&font_rel_off.to_be_bytes());

        let toc_utf = build_utf_section(
            &[
                "CpkTocInfo",
                "DirName",
                "FileName",
                "FileSize",
                "FileOffset",
                "bmn/us",
                "drc_test.bmn",
                "font/us",
                "normal.fnt",
            ],
            &[
                (0x5A, 11, None), // DirName (string)
                (0x5A, 19, None), // FileName (string)
                (0x54, 28, None), // FileSize (u32)
                (0x56, 37, None), // FileOffset (u64)
            ],
            20,
            &rows,
            2,
        );

        let mut cpk = vec![0u8; 0x1000];
        cpk[..hdr_utf.len()].copy_from_slice(&hdr_utf);
        cpk[0x800..0x800 + toc_utf.len()].copy_from_slice(&toc_utf);
        cpk[0xc00..0xc00 + bmn_payload.len()].copy_from_slice(bmn_payload);
        cpk[0xd00..0xd00 + font_payload.len()].copy_from_slice(font_payload);
        fs::write(content_dir.join("menu.cpk"), &cpk).unwrap();

        let manifest = extract_classic_assets(&tmp.join("dump"), &install_root).unwrap();
        assert_eq!(manifest.source_region, "USA/EUR");
        assert_eq!(manifest.bmn_files, vec!["bmn/us/drc_test.bmn"]);
        assert_eq!(manifest.font_files, vec!["font/us/normal.fnt"]);
        assert!(manifest.warnings.is_empty());

        let status = status_for_install_root(&install_root);
        assert!(status.extracted);
        assert_eq!(
            fs::read(
                status
                    .output_dir
                    .join("bmn")
                    .join("us")
                    .join("drc_test.bmn")
            )
            .unwrap(),
            bmn_payload
        );
        let _ = fs::remove_dir_all(&tmp);
    }
}
