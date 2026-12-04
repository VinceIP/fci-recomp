//! Where everything is. The launcher is portable: it keeps everything in the folder it is in.
//!
//!   <root>/FCI Launcher.exe
//!   <root>/source/<version>/      a release of fci-recomp, as its zip holds it
//!   <root>/build/                 the work folder all versions share: lift, build, object cache
//!   <root>/FarCryInstincts/  <root>/FarCryEvolution/    the games (as BuildGame.cmd puts them)
//!   <root>/logs/                  one log per build
//!   <root>/launcher.json          the launcher's own state: the discs chosen, settings sync
//!
//! Save data stays where the games keep it, in %APPDATA%\fci-recomp. A folder that BuildGame.cmd built
//! in (a release extracted with FarCryInstincts\ beside it) works the same: the games there are found.

use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use std::path::{Path, PathBuf};

use crate::titles::{Title, TITLES};

/// where the launcher offers to move itself when its folder is a poor place to build
pub const SUGGESTED_ROOT: &str = r"C:\Games\fci-recomp";

/// what a release zip holds beside the launcher (tests/test_package.py keeps this in step with the zip)
pub const RELEASE_ENTRIES: [&str; 17] = [
    "BuildEditor.cmd",
    "BuildGame.cmd",
    "CHANGELOG.md",
    "LICENSE",
    "README.md",
    "recomplauncher.json",
    "THIRD_PARTY.md",
    "data",
    "deps",
    "fci-recomp.py",
    "patches",
    "python",
    "re",
    "requirements.txt",
    "src",
    "toolchain",
    "tools",
];

pub fn root() -> PathBuf {
    if let Some(dir) = std::env::var_os("FCI_LAUNCHER_ROOT") {
        return PathBuf::from(dir);
    }
    std::env::current_exe()
        .ok()
        .and_then(|p| p.parent().map(Path::to_path_buf))
        .unwrap_or_else(|| PathBuf::from("."))
}

pub fn work() -> PathBuf {
    root().join("build")
}

pub fn logs() -> PathBuf {
    root().join("logs")
}

pub fn install(title: &Title) -> PathBuf {
    root().join(title.folder)
}

pub fn sources() -> PathBuf {
    root().join("source")
}

/// the Python a release carries (tools/package.py), which BuildGame.cmd runs too
pub fn python(source: &Path) -> PathBuf {
    if let Some(p) = std::env::var_os("FCI_PYTHON") {
        return PathBuf::from(p);
    }
    source.join("python").join("python.exe")
}

#[derive(Default, Serialize, Deserialize)]
#[serde(default)]
pub struct State {
    /// per title key: the disc image or folder last chosen
    pub discs: BTreeMap<String, String>,
    /// settings saved for one game are saved for the other too
    pub sync_settings: bool,
}

fn state_file() -> PathBuf {
    root().join("launcher.json")
}

pub fn load_state() -> State {
    std::fs::read_to_string(state_file()).ok().and_then(|t| serde_json::from_str(&t).ok()).unwrap_or_default()
}

pub fn save_state(state: &State) -> Result<(), String> {
    let text = serde_json::to_string_pretty(state).map_err(|e| e.to_string())?;
    std::fs::write(state_file(), text).map_err(|e| format!("saving {}: {e}", state_file().display()))
}

/// A version as a sortable key, the order the host list's MIN_BUILD uses (tools/hostlist/lobby.js
/// compareBuilds): the three numbers, then a release above its pre-releases, then pre-releases by label
/// (alpha < beta < rc) and number. "0.3.0" is [0,3,0,1]; "0.3.0-beta.2" is [0,3,0,0,2,2]. Build metadata
/// ("+abc") is ignored; anything else that does not parse is the empty key, older than every version.
pub fn version_key(v: &str) -> Vec<u64> {
    let v = v.trim().trim_start_matches('v');
    let v = v.split('+').next().unwrap_or("");
    let (numbers, pre) = match v.split_once('-') {
        Some((n, p)) => (n, Some(p)),
        None => (v, None),
    };
    let parts: Vec<&str> = numbers.split('.').collect();
    if parts.len() != 3 || parts.iter().any(|p| p.is_empty() || p.len() > 5 || !p.bytes().all(|b| b.is_ascii_digit())) {
        return Vec::new();
    }
    let mut key: Vec<u64> = parts.iter().map(|p| p.parse().unwrap_or(0)).collect();
    match pre {
        None => key.push(1),
        Some(pre) => {
            let label: String = pre.chars().take_while(|c| c.is_ascii_lowercase()).collect();
            let number = pre[label.len()..].trim_start_matches('.');
            let rank = match label.as_str() {
                "alpha" => 1,
                "beta" => 2,
                "rc" => 3,
                _ => return Vec::new(),
            };
            if number.is_empty() || number.len() > 5 || !number.bytes().all(|b| b.is_ascii_digit()) {
                return Vec::new();
            }
            key.extend([0, rank, number.parse().unwrap_or(0)]);
        }
    }
    key
}

/// a pre-release ("0.3.0-beta.2"): its launcher also looks for newer pre-releases
pub fn is_prerelease(v: &str) -> bool {
    version_key(v).get(3) == Some(&0)
}

pub fn newer(a: &str, b: &str) -> bool {
    version_key(a) > version_key(b)
}

/// a release source: a folder with fci-recomp.py that speaks the launcher's protocol
#[derive(Clone, Serialize)]
pub struct Source {
    pub version: String,
    pub path: PathBuf,
}

/// 2 from 0.2.4: the release carries Python (python/) and the compiler, and asks for no license
pub const PROTOCOL: u64 = 2;

/// the events protocol a release in dir speaks (tools/events.py), whether or not this launcher speaks it
pub fn read_protocol(dir: &Path) -> Option<u64> {
    let events = std::fs::read_to_string(dir.join("tools").join("events.py")).ok()?;
    events.lines().find_map(|l| l.strip_prefix("PROTOCOL = "))?.trim().parse::<u64>().ok()
}

/// the version of the fci-recomp.py in dir, when it is one the launcher can drive
pub fn read_source(dir: &Path) -> Option<Source> {
    let script = std::fs::read_to_string(dir.join("fci-recomp.py")).ok()?;
    if read_protocol(dir)? != PROTOCOL {
        return None;
    }
    let version = script.lines().find_map(|l| l.strip_prefix("VERSION = "))?.trim().trim_matches('"').to_string();
    Some(Source { version, path: dir.to_path_buf() })
}

/// the newest source here: one under source/, or the root itself when it is an extracted release
pub fn current_source() -> Option<Source> {
    let mut found: Vec<Source> = std::fs::read_dir(sources())
        .into_iter()
        .flatten()
        .flatten()
        .filter(|e| !e.file_name().to_string_lossy().ends_with(".partial"))
        .filter_map(|e| read_source(&e.path()))
        .collect();
    found.extend(read_source(&root()));
    found.into_iter().max_by(|a, b| version_key(&a.version).cmp(&version_key(&b.version)))
}

/// what may go wrong with the folder the launcher is in, said before anything is built there
pub fn root_warnings() -> Vec<String> {
    let root = root();
    let text = root.to_string_lossy().to_lowercase();
    let mut found = Vec::new();
    let temp = std::env::temp_dir().to_string_lossy().to_lowercase();
    if !temp.is_empty() && text.starts_with(&temp) {
        found.push(
            "The launcher is running from a temporary folder (inside a zip?). Move FCI Launcher.exe to a \
             folder of its own, such as C:\\Games\\fci-recomp, and start it there."
                .into(),
        );
    }
    if text.contains("onedrive") {
        found.push(
            "This folder is in OneDrive, which can lock or upload the build's files while it runs. A folder \
             outside OneDrive, such as C:\\Games\\fci-recomp, works best."
                .into(),
        );
    }
    if text.contains("program files") {
        found.push("Folders in Program Files are not writable without administrator rights. Choose another folder.".into());
    }
    if let Some(home) = std::env::var_os("USERPROFILE").map(PathBuf::from) {
        for name in ["Desktop", "Downloads", "Documents"] {
            if root == home.join(name) {
                found.push(format!(
                    "The launcher puts several folders beside itself. Give it a folder of its own instead of {name}, \
                     such as C:\\Games\\fci-recomp."
                ));
            }
        }
    }
    if root.to_string_lossy().chars().count() > 100 {
        found.push("This folder's path is long; the build's deepest files may not fit. A shorter folder, such as C:\\Games\\fci-recomp, is safer.".into());
    }
    let probe = root.join(".write-test");
    if std::fs::write(&probe, b"").is_err() {
        found.push("This folder is not writable. Move the launcher to a folder you can write to.".into());
    }
    let _ = std::fs::remove_file(probe);
    found
}

/// the folder to move to, when a move is worth offering: this folder has a warning, no game is built here
/// yet (the disc's files copied so far are copied again from the disc) and C:\Games\fci-recomp is free
pub fn move_target(warnings: &[String]) -> Option<PathBuf> {
    if warnings.is_empty() || TITLES.iter().any(|t| install(t).join(t.game_exe).exists()) {
        return None;
    }
    let target = PathBuf::from(SUGGESTED_ROOT);
    let free = std::fs::read_dir(&target).map(|mut d| d.next().is_none()).unwrap_or(!target.exists());
    (free && target != root()).then_some(target)
}

fn copy_all(from: &Path, to: &Path) -> std::io::Result<()> {
    if from.is_dir() {
        std::fs::create_dir_all(to)?;
        for e in std::fs::read_dir(from)? {
            let e = e?;
            copy_all(&e.path(), &to.join(e.file_name()))?;
        }
        Ok(())
    } else {
        std::fs::copy(from, to).map(|_| ())
    }
}

/// the launcher, the release and the disc choices copied into target, laid out as the launcher keeps them;
/// returns the copied launcher. This folder stays as it was. From an extracted zip only the zip's own files
/// are copied: anything else beside the launcher (a Desktop's) isn't ours.
pub fn copy_to(target: &Path, source: &Source) -> Result<PathBuf, String> {
    let fail = |what: &str, e: std::io::Error| format!("copying {what} to {}: {e}", target.display());
    let exe = std::env::current_exe().map_err(|e| e.to_string())?;
    let to_source = target.join("source").join(&source.version);
    std::fs::create_dir_all(&to_source).map_err(|e| fail("fci-recomp", e))?;
    if source.path == root() {
        for name in RELEASE_ENTRIES {
            let from = root().join(name);
            if from.exists() {
                copy_all(&from, &to_source.join(name)).map_err(|e| fail(name, e))?;
            }
        }
    } else {
        copy_all(&source.path, &to_source).map_err(|e| fail("fci-recomp", e))?;
    }
    if state_file().exists() {
        std::fs::copy(state_file(), target.join("launcher.json")).map_err(|e| fail("launcher.json", e))?;
    }
    let new_exe = target.join(exe.file_name().unwrap_or_default());
    std::fs::copy(&exe, &new_exe).map_err(|e| fail("the launcher", e))?;
    Ok(new_exe)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_move_copies_the_release_and_nothing_else_beside_it() {
        let base = std::env::temp_dir().join(format!("fci-move-{}", std::process::id()));
        let (here, target) = (base.join("OneDrive").join("Desktop"), base.join("Games"));
        std::fs::create_dir_all(here.join("tools")).unwrap();
        std::fs::write(here.join("fci-recomp.py"), "VERSION = \"9.9.9\"\n").unwrap();
        std::fs::write(here.join("tools").join("events.py"), format!("PROTOCOL = {PROTOCOL}\n")).unwrap();
        std::fs::write(here.join("launcher.json"), "{}").unwrap();
        std::fs::write(here.join("holiday.jpg"), "a Desktop's own file").unwrap();
        std::env::set_var("FCI_LAUNCHER_ROOT", &here);
        let source = current_source().unwrap();
        let exe = copy_to(&target, &source).unwrap();
        let copied = target.join("source").join("9.9.9");
        assert!(copied.join("fci-recomp.py").exists() && copied.join("tools").join("events.py").exists());
        assert!(!copied.join("holiday.jpg").exists() && !copied.join("launcher.json").exists());
        assert!(target.join("launcher.json").exists() && exe.exists());
        std::env::set_var("FCI_LAUNCHER_ROOT", &target);
        assert_eq!(current_source().unwrap().path, copied); // the moved launcher finds the release
        let _ = std::fs::remove_dir_all(&base);
    }

    #[test]
    fn a_release_is_newer_than_its_beta() {
        assert!(newer("0.3.0", "0.3.0-beta.1"));
        assert!(newer("0.3.0-beta.1", "0.2.4"));
        assert!(newer("0.2.10", "0.2.9"));
        assert!(!newer("v0.2.4", "0.2.4"));
    }

    // the same order as tools/hostlist/lobby.test.mjs "builds: ..." (the list's MIN_BUILD)
    #[test]
    fn versions_order_as_the_host_list_does() {
        let order = ["", "garbage", "1.0", "0.3.0-dev.1", "0.2.4", "0.3.0-alpha.3", "0.3.0-beta.1", "0.3.0-beta.2", "0.3.0-beta.10",
            "0.3.0-rc.1", "0.3.0", "0.3.1-beta.1", "0.10.0"];
        for (i, a) in order.iter().enumerate() {
            for (j, b) in order.iter().enumerate() {
                let want = if i < 4 && j < 4 { std::cmp::Ordering::Equal } else { i.cmp(&j) };
                assert_eq!(version_key(a).cmp(&version_key(b)), want, "{a} vs {b}");
            }
        }
        assert_eq!(version_key("v0.3.0-beta.2"), version_key("0.3.0-beta2"));
        assert_eq!(version_key("0.3.0+abc123"), version_key("0.3.0"));
        assert!(is_prerelease("0.3.0-beta.2") && !is_prerelease("0.3.0") && !is_prerelease("junk"));
    }
}
