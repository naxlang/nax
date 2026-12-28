//! Package module index: scans a package directory into a `ModulePath -> ModuleUnit` index.
//!
//! Applies the same rules as `src/module_index.c`:
//! - a `.n` / `.x` file without `mod` is a standalone file module
//! - a leading `mod X` makes the file join its directory's directory module
//! - an optional file-level `#!target <t1>[, <t2> ...]` at the top of a file filters the entire file
//!   regardless of whether `mod` is present
//! - `<directory>/<directory>.n` is the canonical directory-module entry
//! - only a single-file nested directory module may omit `mod`
//! - `mod` in the package root must equal `package.toml.name`, in a normal subdirectory the directory basename
//! - the scan stops at a nested package.toml

use std::collections::{HashMap, HashSet};
use std::path::Path;
use std::sync::Mutex;

use lazy_static::lazy_static;

pub const MOD_DECL_IDENT: &str = "mod";
const TARGET_LABEL: &str = "target";
const PACKAGE_TOML: &str = "package.toml";

/// nax source extensions, `.n` compiles in normal mode and `.x` in x mode
pub const SOURCE_EXT_N: &str = ".n";
pub const SOURCE_EXT_X: &str = ".x";

/// Mirrors `module_source_ext` in `src/module_index.c`.
pub fn source_ext(filename: &str) -> Option<&'static str> {
    if filename.ends_with(SOURCE_EXT_N) {
        Some(SOURCE_EXT_N)
    } else if filename.ends_with(SOURCE_EXT_X) {
        Some(SOURCE_EXT_X)
    } else {
        None
    }
}

/// Whether the path names a nax source file of either mode.
pub fn is_source_path(path: &str) -> bool {
    source_ext(path).is_some()
}

/// Whether a bare extension (as returned by `Path::extension`, no leading dot) is a nax source.
pub fn is_source_extension(ext: &str) -> bool {
    ext == "n" || ext == "x"
}

/// Strip a trailing `.n` / `.x` from a path or module ident.
pub fn strip_source_ext(name: &str) -> &str {
    match source_ext(name) {
        Some(ext) => &name[..name.len() - ext.len()],
        None => name,
    }
}

const OS_NAMES: [&str; 3] = ["linux", "darwin", "windows"];
const ARCH_NAMES: [&str; 3] = ["amd64", "arm64", "riscv64"];

#[derive(Debug, Clone)]
pub struct ModuleUnit {
    /// "" is the package root module, otherwise like "utils" / "net.http"
    pub module_path: String,
    /// Symbol table prefix: <package_name>[.<module_path>]
    pub module_ident: String,
    /// Internal symbol/scope prefix, qualified by the concrete package directory
    pub module_key: String,
    /// true when the module is named by its directory
    pub is_dir_module: bool,
    /// Absolute paths of the active source parts, sorted in path byte order
    pub sources: Vec<String>,
}

#[derive(Debug, Clone)]
pub struct ModuleIndexError {
    pub rel_path: String,
    pub message: String,
}

#[derive(Debug, Clone)]
pub struct PackageUnit {
    pub package_dir: String,
    pub package_name: String,
    /// module_path -> ModuleUnit
    pub modules: HashMap<String, ModuleUnit>,
    /// active source path -> module_path
    pub sources: HashMap<String, String>,
    pub errors: Vec<ModuleIndexError>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SourceHeader {
    pub mod_ident: Option<String>,
    pub active: bool,
    pub errors: Vec<String>,
}

lazy_static! {
    static ref PACKAGE_UNITS: Mutex<HashMap<String, PackageUnit>> = Mutex::new(HashMap::new());
}

pub fn build_os() -> String {
    std::env::var("BUILD_OS")
        .ok()
        .filter(|v| !v.is_empty())
        .unwrap_or_else(|| crate::analyzer::target_os().to_string())
}

pub fn build_arch() -> String {
    std::env::var("BUILD_ARCH")
        .ok()
        .filter(|v| !v.is_empty())
        .unwrap_or_else(|| crate::analyzer::target_arch().to_string())
}

/// Evaluate a single positive `#target` / `#!target` item such as `linux`, `arm64`, or `darwin_arm64`.
pub fn eval_target_item(name: &str, os: &str, arch: &str) -> Result<bool, String> {
    let (item_os, item_arch) = if let Some(underscore) = name.find('_') {
        let o = &name[..underscore];
        let a = &name[underscore + 1..];
        if !OS_NAMES.contains(&o) || !ARCH_NAMES.contains(&a) {
            return Err(format!("unknown target '{}'", name));
        }
        (Some(o), Some(a))
    } else if OS_NAMES.contains(&name) {
        (Some(name), None)
    } else if ARCH_NAMES.contains(&name) {
        (None, Some(name))
    } else {
        return Err(format!("unknown target '{}'", name));
    };

    Ok(item_os.map_or(true, |o| o == os) && item_arch.map_or(true, |a| a == arch))
}

fn ident_is_valid(ident: &str) -> bool {
    ident.as_bytes().first().map_or(false, |c| c.is_ascii_alphabetic() || *c == b'_')
}

fn is_ident_byte(b: u8) -> bool {
    b.is_ascii_alphanumeric() || b == b'_'
}

pub fn module_ident_join(package_name: &str, module_path: &str) -> String {
    if module_path.is_empty() {
        package_name.to_string()
    } else {
        format!("{}.{}", package_name, module_path)
    }
}

pub fn module_key_join(package_dir: &str, module_path: &str) -> String {
    let identity = std::fs::canonicalize(package_dir)
        .ok()
        .and_then(|path| path.to_str().map(str::to_string))
        .unwrap_or_else(|| package_dir.to_string());
    let hash = identity
        .as_bytes()
        .iter()
        .fold(1469598103934665603u64, |hash, byte| (hash ^ u64::from(*byte)).wrapping_mul(1099511628211));
    module_ident_join(&format!("__pkg_{hash:016x}"), module_path)
}

pub fn module_source_rel_path(package_dir: &str, source_path: &str) -> String {
    let rel = source_path.strip_prefix(package_dir).unwrap_or(source_path);
    rel.trim_start_matches(['/', '\\']).replace('\\', "/")
}

fn skip_ws_and_comments(bytes: &[u8], mut i: usize) -> usize {
    while i < bytes.len() {
        match bytes[i] {
            b' ' | b'\t' | b'\r' | b'\n' => i += 1,
            b'/' if i + 1 < bytes.len() && bytes[i + 1] == b'/' => {
                i += 2;
                while i < bytes.len() && bytes[i] != b'\n' {
                    i += 1;
                }
            }
            b'/' if i + 1 < bytes.len() && bytes[i + 1] == b'*' => {
                i += 2;
                while i + 1 < bytes.len() && !(bytes[i] == b'*' && bytes[i + 1] == b'/') {
                    i += 1;
                }
                i = (i + 2).min(bytes.len());
            }
            _ => break,
        }
    }
    i
}

/// Skip spaces, tabs and single-line block comments. Returns None if a block comment spans a newline.
fn skip_inline_ws(bytes: &[u8], mut i: usize) -> Option<usize> {
    while i < bytes.len() {
        match bytes[i] {
            b' ' | b'\t' | b'\r' => i += 1,
            b'/' if i + 1 < bytes.len() && bytes[i + 1] == b'*' => {
                i += 2;
                let mut closed = false;
                while i + 1 < bytes.len() {
                    if bytes[i] == b'\n' {
                        return None;
                    }
                    if bytes[i] == b'*' && bytes[i + 1] == b'/' {
                        i += 2;
                        closed = true;
                        break;
                    }
                    i += 1;
                }
                if !closed {
                    return None;
                }
            }
            _ => break,
        }
    }
    Some(i)
}

fn eval_target_slice(slice: &str, os: &str, arch: &str) -> Result<bool, String> {
    let bytes = slice.as_bytes();
    let mut i = 0usize;
    let mut matched = false;

    loop {
        i = skip_inline_ws(bytes, i).ok_or_else(|| "unexpected newline in #!target directive".to_string())?;

        let start = i;
        while i < bytes.len() && is_ident_byte(bytes[i]) {
            i += 1;
        }
        let name = if i > start {
            &slice[start..i]
        } else if i < bytes.len() {
            &slice[i..i + 1]
        } else {
            ""
        };
        let item_match = eval_target_item(name, os, arch)?;
        matched = matched || item_match;

        i = skip_inline_ws(bytes, i).ok_or_else(|| "unexpected newline in #!target directive".to_string())?;
        if i < bytes.len() && bytes[i] == b',' {
            i += 1;
            continue;
        }
        break;
    }

    i = skip_ws_and_comments(bytes, i);
    if i < bytes.len() {
        return Err("unexpected token in #!target directive".to_string());
    }

    Ok(matched)
}

/// Read optional leading `#!target <t1>[, <t2> ...]` and optional leading `mod <ident>`.
/// `#!target` filters the whole file regardless of whether `mod` is present.
pub fn read_source_header(source: &str, os: &str, arch: &str) -> SourceHeader {
    let bytes = source.as_bytes();
    let mut i = 0usize;

    // UTF-8 BOM
    if bytes.len() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF {
        i = 3;
    }

    let mut active = true;
    let mut errors = Vec::new();

    i = skip_ws_and_comments(bytes, i);

    if i + 1 < bytes.len() && bytes[i] == b'#' && bytes[i + 1] == b'!' {
        i += 2;
        let label_start = i;
        while i < bytes.len() && is_ident_byte(bytes[i]) {
            i += 1;
        }
        let label = &source[label_start..i];
        if label != TARGET_LABEL {
            errors.push(format!("unknown file label '{}'", label));
            return SourceHeader {
                mod_ident: None,
                active: false,
                errors,
            };
        }

        let target_start = i;
        while i < bytes.len() && bytes[i] != b'\n' {
            if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'/' {
                while i < bytes.len() && bytes[i] != b'\n' {
                    i += 1;
                }
                break;
            }
            if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'*' {
                i += 2;
                while i + 1 < bytes.len() && !(bytes[i] == b'*' && bytes[i + 1] == b'/') {
                    i += 1;
                }
                i = (i + 2).min(bytes.len());
                continue;
            }
            i += 1;
        }

        match eval_target_slice(&source[target_start..i], os, arch) {
            Ok(matched) => active = matched,
            Err(err) => {
                errors.push(err);
                active = false;
            }
        }

        i = skip_ws_and_comments(bytes, i);
        if i + 1 < bytes.len() && bytes[i] == b'#' && bytes[i + 1] == b'!' {
            i += 2;
            let next_start = i;
            while i < bytes.len() && is_ident_byte(bytes[i]) {
                i += 1;
            }
            let next_label = &source[next_start..i];
            if next_label == TARGET_LABEL {
                errors.push("#!target redeclared".to_string());
            } else {
                errors.push(format!("unknown file label '{}'", next_label));
            }
            return SourceHeader {
                mod_ident: None,
                active: false,
                errors,
            };
        }
    }

    let rest = &source[i.min(source.len())..];
    let Some(after_mod) = rest.strip_prefix(MOD_DECL_IDENT) else {
        return SourceHeader {
            mod_ident: None,
            active,
            errors,
        };
    };

    // mod must be followed by a space or tab, otherwise this is just an identifier starting with mod
    if !after_mod.starts_with(' ') && !after_mod.starts_with('\t') {
        return SourceHeader {
            mod_ident: None,
            active,
            errors,
        };
    }

    let Some(ws_end) = skip_inline_ws(after_mod.as_bytes(), 0) else {
        return SourceHeader {
            mod_ident: None,
            active,
            errors,
        };
    };

    let ident: String = after_mod[ws_end..].chars().take_while(|c| c.is_ascii_alphanumeric() || *c == '_').collect();
    let mod_ident = if ident.is_empty() { None } else { Some(ident) };

    SourceHeader {
        mod_ident,
        active,
        errors,
    }
}

/// Read the leading mod declaration of a source file, skipping BOM/whitespace/comments and optional `#!target`.
pub fn read_mod_decl(source: &str) -> Option<String> {
    read_source_header(source, &build_os(), &build_arch()).mod_ident
}

fn read_source_header_from_file(path: &str, os: &str, arch: &str) -> SourceHeader {
    match std::fs::read_to_string(path) {
        Ok(source) => read_source_header(&source, os, arch),
        Err(_) => SourceHeader {
            mod_ident: None,
            active: true,
            errors: Vec::new(),
        },
    }
}

#[derive(Debug, Clone)]
struct ScanSource {
    path: String,
    rel_dir: String,
    base: String,
    mod_ident: Option<String>,
    active: bool,
    header_errors: Vec<String>,
}

fn scan_dir(
    dir: &Path,
    rel_dir: &str,
    sources: &mut Vec<ScanSource>,
    visited: &mut HashSet<String>,
    overlay: Option<(&str, &str)>,
    os: &str,
    arch: &str,
) {
    let identity = std::fs::canonicalize(dir)
        .ok()
        .and_then(|path| path.to_str().map(str::to_string))
        .unwrap_or_else(|| dir.to_string_lossy().to_string());
    if !visited.insert(identity) {
        return;
    }

    let Ok(entries) = std::fs::read_dir(dir) else {
        return;
    };

    let mut names: Vec<String> = entries
        .filter_map(|e| e.ok())
        .filter_map(|e| e.file_name().to_str().map(|s| s.to_string()))
        .filter(|name| !name.starts_with('.'))
        .collect();
    names.sort();

    for name in names {
        let full_path = dir.join(&name);

        if full_path.is_dir() {
            // a nested package owns a separate PackageInstanceId and is not part of this scan
            if full_path.join(PACKAGE_TOML).exists() {
                continue;
            }

            let child_rel = if rel_dir.is_empty() { name.clone() } else { format!("{}/{}", rel_dir, name) };
            scan_dir(&full_path, &child_rel, sources, visited, overlay, os, arch);
            continue;
        }

        if source_ext(&name).is_none() {
            continue;
        }

        let base = strip_source_ext(&name).to_string();
        let path = full_path.to_str().unwrap_or("").to_string();
        let mut header = match overlay {
            Some((overlay_path, source)) if overlay_path == path => read_source_header(source, os, arch),
            _ => read_source_header_from_file(&path, os, arch),
        };
        if let Some((_, suffix)) = base.rsplit_once('.') {
            if eval_target_item(suffix, os, arch).is_ok() {
                header.errors.push(format!(
                    "a file name does not choose a target, rename the file and begin it with '#!target {}'",
                    suffix
                ));
            }
        }

        sources.push(ScanSource {
            path,
            rel_dir: rel_dir.to_string(),
            base,
            mod_ident: header.mod_ident,
            active: header.active,
            header_errors: header.errors,
        });
    }
}

fn is_dir_entry(src: &ScanSource, package_name: &str) -> bool {
    if src.rel_dir.is_empty() {
        src.base == package_name
    } else {
        src.base == src.rel_dir.rsplit('/').next().unwrap_or(&src.rel_dir)
    }
}

fn layout_desc(package_dir: &str, unit: &ModuleUnit) -> String {
    let first = unit
        .sources
        .first()
        .map(|s| module_source_rel_path(package_dir, s))
        .unwrap_or_else(|| "?".to_string());
    format!(
        "{} ({})",
        first,
        if unit.is_dir_module {
            "part of directory module"
        } else {
            "standalone file module"
        }
    )
}

fn build_package_unit(package_dir: &str, package_name: &str, overlay: Option<(&str, &str)>) -> PackageUnit {
    let mut pu = PackageUnit {
        package_dir: package_dir.to_string(),
        package_name: package_name.to_string(),
        modules: HashMap::new(),
        sources: HashMap::new(),
        errors: Vec::new(),
    };

    let os = build_os();
    let arch = build_arch();

    let mut sources: Vec<ScanSource> = Vec::new();
    scan_dir(Path::new(package_dir), "", &mut sources, &mut HashSet::new(), overlay, &os, &arch);

    // directory enumeration order must not affect the result
    sources.sort_by(|a, b| a.path.cmp(&b.path));

    let mut dir_entries: HashMap<String, &ScanSource> = HashMap::new();
    let mut dir_mod_parts: HashSet<String> = HashSet::new();
    let mut conflicted_modules = HashSet::new();

    for src in &sources {
        let rel_path = module_source_rel_path(package_dir, &src.path);
        let mut valid = true;

        for msg in &src.header_errors {
            pu.errors.push(ModuleIndexError {
                rel_path: rel_path.clone(),
                message: msg.clone(),
            });
            valid = false;
        }

        // an inactive file's mod header still has to be checked
        if let Some(mod_ident) = &src.mod_ident {
            if !ident_is_valid(mod_ident) {
                pu.errors.push(ModuleIndexError {
                    rel_path: rel_path.clone(),
                    message: format!("'mod {}' is not a valid identifier", mod_ident),
                });
                valid = false;
            } else if src.rel_dir.is_empty() {
                if mod_ident != package_name {
                    pu.errors.push(ModuleIndexError {
                        rel_path: rel_path.clone(),
                        message: format!(
                            "'mod {}' does not match package name '{}', use 'mod {}'",
                            mod_ident, package_name, package_name
                        ),
                    });
                    valid = false;
                }
            } else {
                let dir_name = src.rel_dir.rsplit('/').next().unwrap_or(&src.rel_dir);
                if mod_ident != dir_name {
                    pu.errors.push(ModuleIndexError {
                        rel_path: rel_path.clone(),
                        message: format!("'mod {}' does not match directory '{}', use 'mod {}'", mod_ident, dir_name, dir_name),
                    });
                    valid = false;
                }
            }
        }

        if !valid {
            continue;
        }

        if !src.active {
            if src.mod_ident.is_some() {
                dir_mod_parts.insert(src.rel_dir.replace('/', "."));
            }
            continue;
        }

        let dir_entry = is_dir_entry(src, package_name);
        let (module_path, is_dir_module) = if src.mod_ident.is_some() || dir_entry {
            let mp = src.rel_dir.replace('/', ".");
            if src.mod_ident.is_some() {
                dir_mod_parts.insert(mp.clone());
            }
            (mp, true)
        } else if src.rel_dir.is_empty() {
            (src.base.clone(), false)
        } else {
            (format!("{}.{}", src.rel_dir.replace('/', "."), src.base), false)
        };

        if is_dir_module && dir_entry {
            dir_entries.insert(module_path.clone(), src);
        }

        pu.sources.insert(src.path.clone(), module_path.clone());

        if let Some(existing) = pu.modules.get_mut(&module_path) {
            // only an identical full ModuleId is a conflict
            if existing.is_dir_module && is_dir_module {
                existing.sources.push(src.path.clone());
                continue;
            }

            let conflict = ModuleUnit {
                module_path: module_path.clone(),
                module_ident: module_ident_join(package_name, &module_path),
                module_key: module_key_join(package_dir, &module_path),
                is_dir_module,
                sources: vec![src.path.clone()],
            };
            let existing_desc = layout_desc(package_dir, existing);
            if conflicted_modules.insert(module_path) {
                pu.errors.push(ModuleIndexError {
                    rel_path,
                    message: format!(
                        "module {} is defined by two layouts: {} and {}",
                        conflict.module_ident,
                        existing_desc,
                        layout_desc(package_dir, &conflict)
                    ),
                });
            }
            continue;
        }

        pu.modules.insert(
            module_path.clone(),
            ModuleUnit {
                module_ident: module_ident_join(package_name, &module_path),
                module_key: module_key_join(package_dir, &module_path),
                module_path,
                is_dir_module,
                sources: vec![src.path.clone()],
            },
        );
    }

    for unit in pu.modules.values() {
        if !unit.is_dir_module {
            continue;
        }

        let expected = if unit.module_path.is_empty() {
            package_name
        } else {
            unit.module_path.rsplit('.').next().unwrap_or(&unit.module_path)
        };
        let Some(entry) = dir_entries.get(&unit.module_path) else {
            pu.errors.push(ModuleIndexError {
                rel_path: unit.sources.first().map(|path| module_source_rel_path(package_dir, path)).unwrap_or_default(),
                message: format!(
                    "directory module {} must have entry '{}.n' declaring 'mod {}'",
                    unit.module_ident, expected, expected
                ),
            });
            continue;
        };

        let multi_part = unit.sources.len() > 1 || dir_mod_parts.contains(&unit.module_path);
        if (unit.module_path.is_empty() || multi_part) && entry.mod_ident.is_none() {
            pu.errors.push(ModuleIndexError {
                rel_path: module_source_rel_path(package_dir, &entry.path),
                message: format!("module {} requires 'mod {}' in '{}.n'", unit.module_ident, expected, expected),
            });
        }
    }

    for unit in pu.modules.values_mut() {
        unit.sources.sort();
    }

    pu
}

/// Load (cached) the package module index
pub fn package_unit_load(package_dir: &str, package_name: &str) -> PackageUnit {
    let mut cache = PACKAGE_UNITS.lock().unwrap();
    if let Some(pu) = cache.get(package_dir) {
        return pu.clone();
    }

    let pu = build_package_unit(package_dir, package_name, None);
    cache.insert(package_dir.to_string(), pu.clone());
    pu
}

/// Build an uncached package index with one in-memory source overlay.
pub fn package_unit_with_overlay(package_dir: &str, package_name: &str, source_path: &str, source: &str) -> PackageUnit {
    build_package_unit(package_dir, package_name, Some((source_path, source)))
}

/// The index must be rebuilt when a source file inside the package changes
pub fn package_unit_invalidate(source_path: &str) {
    let mut cache = PACKAGE_UNITS.lock().unwrap();
    cache.retain(|package_dir, _| !source_path.starts_with(package_dir.as_str()));
}

pub fn package_unit_reset() {
    PACKAGE_UNITS.lock().unwrap().clear();
}

impl PackageUnit {
    pub fn find_module(&self, module_path: &str) -> Option<&ModuleUnit> {
        self.modules.get(module_path)
    }

    pub fn find_source(&self, source_path: &str) -> Option<&ModuleUnit> {
        let module_path = self.sources.get(source_path)?;
        self.modules.get(module_path)
    }

    /// Whether unit contains a source part whose basename is <name>.n or <name>.x
    pub fn unit_has_source_named(unit: &ModuleUnit, name: &str) -> bool {
        let expect_n = format!("{}{}", name, SOURCE_EXT_N);
        let expect_x = format!("{}{}", name, SOURCE_EXT_X);
        unit.sources.iter().any(|source| {
            let basename = Path::new(source).file_name().and_then(|s| s.to_str());
            basename == Some(expect_n.as_str()) || basename == Some(expect_x.as_str())
        })
    }

    /// Collect the other source parts of the module owning source_path
    pub fn sibling_sources(&self, source_path: &str) -> Vec<String> {
        let Some(unit) = self.find_source(source_path) else {
            return Vec::new();
        };
        if !unit.is_dir_module {
            return Vec::new();
        }
        unit.sources.iter().filter(|s| s.as_str() != source_path).cloned().collect()
    }
}

/// Build the module path of an import path: ast_package[1..] joined with "."
pub fn import_module_path(ast_package: &[String]) -> String {
    ast_package.iter().skip(1).cloned().collect::<Vec<_>>().join(".")
}

/// Parent path of module_path, "net.http" -> "net", "net" -> ""
pub fn module_parent_path(module_path: &str) -> String {
    match module_path.rfind('.') {
        Some(i) => module_path[..i].to_string(),
        None => String::new(),
    }
}
