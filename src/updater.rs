use reqwest::blocking::Client;
use serde::Serialize;
use serde_json::Value;
use std::time::Duration;
use url::Url;

pub const CURRENT_VERSION: &str = env!("CARGO_PKG_VERSION");
const LATEST_RELEASE_API: &str =
    "https://api.github.com/repos/sergioregar/OBSMusicPlayer/releases/latest";
const REPO_RELEASES_URL: &str = "https://github.com/sergioregar/OBSMusicPlayer/releases";

#[derive(Clone, Debug, Serialize)]
pub struct UpdateCheckResult {
    pub current_version: String,
    pub latest_version: String,
    pub update_available: bool,
    pub download_url: String,
    pub release_url: String,
    pub release_notes: String,
}

pub fn check_latest_release(skipped_version: &str) -> Result<UpdateCheckResult, String> {
    let client = Client::builder()
        .timeout(Duration::from_secs(8))
        .connect_timeout(Duration::from_secs(6))
        .build()
        .map_err(|e| format!("Updater HTTP client failed: {e}"))?;

    let resp: Value = client
        .get(LATEST_RELEASE_API)
        .header("User-Agent", format!("OBSMusicPlayer/{CURRENT_VERSION}"))
        .header("Accept", "application/vnd.github+json")
        .send()
        .map_err(|e| format!("Update check request failed: {e}"))?
        .error_for_status()
        .map_err(|e| format!("Update check HTTP error: {e}"))?
        .json()
        .map_err(|e| format!("Update check JSON parse failed: {e}"))?;

    parse_release_payload(&resp, CURRENT_VERSION, skipped_version)
}

pub fn parse_release_payload(
    resp: &Value,
    current_version: &str,
    skipped_version: &str,
) -> Result<UpdateCheckResult, String> {
    let is_draft = resp["draft"].as_bool().unwrap_or(false);
    let is_prerelease = resp["prerelease"].as_bool().unwrap_or(false);
    let tag_raw = resp["tag_name"].as_str().unwrap_or("").trim();
    let latest_version = tag_raw.trim_start_matches(['v', 'V']).to_string();

    if latest_version.is_empty() || is_draft || is_prerelease {
        return Ok(UpdateCheckResult {
            current_version: current_version.to_string(),
            latest_version: current_version.to_string(),
            update_available: false,
            download_url: REPO_RELEASES_URL.to_string(),
            release_url: REPO_RELEASES_URL.to_string(),
            release_notes: String::new(),
        });
    }

    let html_url = resp["html_url"]
        .as_str()
        .filter(|u| is_allowed_release_url(u))
        .unwrap_or(REPO_RELEASES_URL)
        .to_string();

    // Prefer the direct Windows Setup.exe installer asset
    let mut setup_url: Option<String> = None;
    if let Some(assets) = resp["assets"].as_array() {
        for asset in assets {
            let name = asset["name"].as_str().unwrap_or("");
            let dl = asset["browser_download_url"].as_str().unwrap_or("");
            if name.to_ascii_lowercase().ends_with("setup.exe") && is_allowed_release_url(dl) {
                setup_url = Some(dl.to_string());
                break;
            }
        }
    }

    let skipped_clean = skipped_version.trim().trim_start_matches(['v', 'V']);
    let is_newer = compare_semver(&latest_version, current_version) > 0;
    let is_skipped = !skipped_clean.is_empty() && compare_semver(&latest_version, skipped_clean) == 0;

    let raw_notes = resp["body"].as_str().unwrap_or("").trim();
    let release_notes: String = raw_notes.chars().take(420).collect();

    Ok(UpdateCheckResult {
        current_version: current_version.to_string(),
        latest_version,
        update_available: is_newer && !is_skipped,
        download_url: setup_url.unwrap_or_else(|| html_url.clone()),
        release_url: html_url,
        release_notes,
    })
}

pub fn parse_semver(ver: &str) -> Option<(u64, u64, u64)> {
    let clean = ver.trim().trim_start_matches(['v', 'V']);
    let base = clean.split(['-', '+']).next()?;
    let mut parts = base.split('.');
    let major = parts.next()?.parse::<u64>().ok()?;
    let minor = parts.next().unwrap_or("0").parse::<u64>().ok()?;
    let patch = parts.next().unwrap_or("0").parse::<u64>().ok()?;
    Some((major, minor, patch))
}

pub fn compare_semver(a: &str, b: &str) -> i8 {
    let Some(va) = parse_semver(a) else {
        return 0;
    };
    let Some(vb) = parse_semver(b) else {
        return 0;
    };
    if va > vb {
        1
    } else if va < vb {
        -1
    } else {
        0
    }
}

pub fn is_allowed_release_url(raw: &str) -> bool {
    let Ok(url) = Url::parse(raw) else {
        return false;
    };
    if url.scheme() != "https" {
        return false;
    }
    let host = url.host_str().unwrap_or("").to_ascii_lowercase();
    if host == "github.com" {
        let path = url.path().to_ascii_lowercase();
        return path.starts_with("/sergioregar/obsmusicplayer/");
    }
    host == "objects.githubusercontent.com"
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn compares_semver_accurately() {
        assert_eq!(compare_semver("0.8.2", "0.8.1"), 1);
        assert_eq!(compare_semver("1.0.0", "0.8.1"), 1);
        assert_eq!(compare_semver("v1.2.0", "1.1.9"), 1);
        assert_eq!(compare_semver("0.8.1", "0.8.1"), 0);
        assert_eq!(compare_semver("0.8.1", "0.8.2"), -1);
    }

    #[test]
    fn enforces_github_url_allowlist() {
        assert!(is_allowed_release_url(
            "https://github.com/sergioregar/OBSMusicPlayer/releases/download/v1.0.1/OBSMusicPlayer-1.0.1-OBS33-Setup.exe"
        ));
        assert!(!is_allowed_release_url(
            "http://github.com/sergioregar/OBSMusicPlayer/releases/tag/v1.0.1"
        ));
        assert!(!is_allowed_release_url(
            "https://github.com/evil/OBSMusicPlayer/releases/tag/v1.0.1"
        ));
        assert!(!is_allowed_release_url("https://example.com/Setup.exe"));
    }

    #[test]
    fn picks_setup_exe_and_respects_skipped_version() {
        let payload = json!({
            "tag_name": "v1.1.0",
            "draft": false,
            "prerelease": false,
            "html_url": "https://github.com/sergioregar/OBSMusicPlayer/releases/tag/v1.1.0",
            "body": "Added update notifications.",
            "assets": [
                {
                    "name": "OBSMusicPlayer-1.1.0-OBS33-win64.zip",
                    "browser_download_url": "https://github.com/sergioregar/OBSMusicPlayer/releases/download/v1.1.0/OBSMusicPlayer-1.1.0-OBS33-win64.zip"
                },
                {
                    "name": "OBSMusicPlayer-1.1.0-OBS33-Setup.exe",
                    "browser_download_url": "https://github.com/sergioregar/OBSMusicPlayer/releases/download/v1.1.0/OBSMusicPlayer-1.1.0-OBS33-Setup.exe"
                }
            ]
        });

        let res = parse_release_payload(&payload, "1.0.1", "").unwrap();
        assert!(res.update_available);
        assert_eq!(res.latest_version, "1.1.0");
        assert!(res.download_url.ends_with("Setup.exe"));

        let skipped = parse_release_payload(&payload, "1.0.1", "1.1.0").unwrap();
        assert!(!skipped.update_available);
    }
}
