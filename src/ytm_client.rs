use base64::Engine;
use reqwest::blocking::Client;
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::sync::Mutex;
use std::time::Duration;
use url::Url;

const YTM_ORIGIN: &str = "https://music.youtube.com";
const YTM_CLIENT_VERSION: &str = "1.20261006.10.00";
const YTM_CONSENT_COOKIE: &str = "SOCS=CAISAiAD";
const WEB_UA: &str = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";

// Song filter token for YouTube Music WEB_REMIX search
const SONGS_FILTER_PARAMS: &str = "EgWKAQIIAWoQEAMQBBAJEAoQBRAREBAQFQ%3D%3D";

// Client profiles for InnerTube /player requests (unciphered HLS + direct audio)
pub const VISIONOS_UA: &str = "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15";
pub const IOS_PRODUCER_UA: &str = "com.google.ios.youtubeproducer/0.147.945 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)";

struct PlayerClient {
    name: &'static str,
    id: &'static str,
    version: &'static str,
    ua: &'static str,
    model: &'static str,
    os: &'static str,
    os_version: &'static str,
}

const VISIONOS: PlayerClient = PlayerClient {
    name: "VISIONOS",
    id: "101",
    version: "1.02",
    ua: VISIONOS_UA,
    model: "RealityDevice17,1",
    os: "visionOS",
    os_version: "26.5.23O471",
};

const IOS_PRODUCER: PlayerClient = PlayerClient {
    name: "IOS_PRODUCER",
    id: "92",
    version: "0.147.945",
    ua: IOS_PRODUCER_UA,
    model: "iPhone16,2",
    os: "iPhone",
    os_version: "18.3.2.22D82",
};

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct TrackInfo {
    pub video_id: String,
    pub title: String,
    pub artist: String,
    pub duration_text: String,
    pub duration_sec: u64,
    pub thumbnail_url: String,
}

#[derive(Clone, Debug)]
pub struct HlsSegment {
    pub start_sec: f64,
    pub duration_sec: f64,
    pub url: String,
}

#[derive(Clone, Debug)]
pub enum ResolvedAudio {
    Hls {
        segments: Vec<HlsSegment>,
        duration_sec: f64,
        user_agent: String,
    },
    DirectMp4 {
        url: String,
        duration_sec: f64,
        user_agent: String,
    },
}

pub struct YtmClient {
    http: Client,
    visitor_data: Mutex<String>,
}

impl YtmClient {
    pub fn new() -> Self {
        let http = Client::builder()
            .timeout(Duration::from_secs(12))
            .connect_timeout(Duration::from_secs(8))
            .build()
            .expect("HTTP client init");
        Self {
            http,
            visitor_data: Mutex::new(String::new()),
        }
    }

    pub fn http(&self) -> &Client {
        &self.http
    }

    fn get_visitor_data(&self) -> String {
        if let Ok(guard) = self.visitor_data.lock() {
            if !guard.is_empty() {
                return guard.clone();
            }
        }
        // Bootstrap a fresh visitorData token from a lightweight search/browse call if empty
        if let Ok(vd) = self.fetch_initial_visitor_data() {
            if let Ok(mut guard) = self.visitor_data.lock() {
                *guard = vd.clone();
            }
            return vd;
        }
        String::new()
    }

    fn store_visitor_data(&self, vd: &str) {
        if !vd.is_empty() {
            if let Ok(mut guard) = self.visitor_data.lock() {
                *guard = vd.to_string();
            }
        }
    }

    fn fetch_initial_visitor_data(&self) -> Result<String, String> {
        let body = json!({
            "context": {
                "client": {
                    "clientName": "WEB_REMIX",
                    "clientVersion": YTM_CLIENT_VERSION,
                    "hl": "en",
                    "gl": "US"
                }
            },
            "browseId": "FEmusic_home"
        });
        let resp: Value = self
            .http
            .post(format!("{YTM_ORIGIN}/youtubei/v1/browse?prettyPrint=false"))
            .header("User-Agent", WEB_UA)
            .header("Origin", YTM_ORIGIN)
            .header("Referer", format!("{YTM_ORIGIN}/"))
            .header("X-YouTube-Client-Name", "67")
            .header("X-YouTube-Client-Version", YTM_CLIENT_VERSION)
            .header("Cookie", YTM_CONSENT_COOKIE)
            .json(&body)
            .send()
            .map_err(|e| format!("Visitor data request failed: {e}"))?
            .error_for_status()
            .map_err(|e| format!("Visitor data HTTP error: {e}"))?
            .json()
            .map_err(|e| format!("Visitor data JSON parse error: {e}"))?;

        resp["responseContext"]["visitorData"]
            .as_str()
            .map(str::to_owned)
            .ok_or_else(|| "Missing visitorData in browse response".to_string())
    }

    /// Search songs on YouTube Music (`WEB_REMIX` InnerTube endpoint).
    /// Also supports pasting a direct YouTube / YouTube Music URL or 11-char videoId.
    pub fn search_songs(&self, query: &str) -> Result<Vec<TrackInfo>, String> {
        let trimmed = query.trim();
        if trimmed.is_empty() {
            return Ok(Vec::new());
        }

        // If user pasted a direct YouTube URL, resolve its metadata directly as a 1-item result.
        if let Some(vid) = extract_video_id_from_url(trimmed) {
            if let Ok(track) = self.lookup_single_track(&vid) {
                return Ok(vec![track]);
            }
        }

        let mut tracks = self.search_with_params(trimmed, Some(SONGS_FILTER_PARAMS))?;
        if tracks.is_empty() {
            // Fallback to unfiltered search (covers non-music videos / remixes / podcasts)
            tracks = self.search_with_params(trimmed, None)?;
        }
        Ok(tracks)
    }

    fn search_with_params(
        &self,
        query: &str,
        params: Option<&str>,
    ) -> Result<Vec<TrackInfo>, String> {
        let mut payload = json!({
            "context": {
                "client": {
                    "clientName": "WEB_REMIX",
                    "clientVersion": YTM_CLIENT_VERSION,
                    "hl": "en",
                    "gl": "US"
                }
            },
            "query": query
        });
        if let Some(p) = params {
            payload["params"] = json!(p);
        }

        let resp: Value = self
            .http
            .post(format!("{YTM_ORIGIN}/youtubei/v1/search?prettyPrint=false"))
            .header("User-Agent", WEB_UA)
            .header("Origin", YTM_ORIGIN)
            .header("Referer", format!("{YTM_ORIGIN}/"))
            .header("X-YouTube-Client-Name", "67")
            .header("X-YouTube-Client-Version", YTM_CLIENT_VERSION)
            .header("Cookie", YTM_CONSENT_COOKIE)
            .json(&payload)
            .send()
            .map_err(|e| format!("Search network error: {e}"))?
            .error_for_status()
            .map_err(|e| format!("Search HTTP error: {e}"))?
            .json()
            .map_err(|e| format!("Search JSON parse error: {e}"))?;

        if let Some(vd) = resp["responseContext"]["visitorData"].as_str() {
            self.store_visitor_data(vd);
        }

        Ok(parse_search_tracks(&resp))
    }

    fn lookup_single_track(&self, video_id: &str) -> Result<TrackInfo, String> {
        let vd = self.get_visitor_data();
        let resp = self.call_player(video_id, &vd, &VISIONOS)?;
        let details = &resp["videoDetails"];
        let title = details["title"]
            .as_str()
            .unwrap_or("Unknown Track")
            .to_string();
        let artist = details["author"]
            .as_str()
            .unwrap_or("YouTube")
            .trim_end_matches(" - Topic")
            .to_string();
        let duration_sec = details["lengthSeconds"]
            .as_str()
            .and_then(|s| s.parse::<u64>().ok())
            .unwrap_or(0);
        let thumbnail_url = details["thumbnail"]["thumbnails"]
            .as_array()
            .and_then(|arr| arr.last())
            .and_then(|t| t["url"].as_str())
            .unwrap_or("")
            .to_string();

        Ok(TrackInfo {
            video_id: video_id.to_string(),
            title,
            artist,
            duration_text: format_duration(duration_sec),
            duration_sec,
            thumbnail_url,
        })
    }

    fn call_player(
        &self,
        video_id: &str,
        visitor_data: &str,
        client: &PlayerClient,
    ) -> Result<Value, String> {
        let mut client_obj = json!({
            "clientName": client.name,
            "clientVersion": client.version,
            "deviceMake": "Apple",
            "deviceModel": client.model,
            "userAgent": client.ua,
            "osName": client.os,
            "osVersion": client.os_version,
            "hl": "en",
            "gl": "US"
        });
        if !visitor_data.is_empty() {
            client_obj["visitorData"] = json!(visitor_data);
        }

        let body = json!({
            "context": { "client": client_obj },
            "videoId": video_id,
            "contentCheckOk": true,
            "racyCheckOk": true
        });

        let mut req = self
            .http
            .post("https://www.youtube.com/youtubei/v1/player?prettyPrint=false")
            .header("User-Agent", client.ua)
            .header("X-YouTube-Client-Name", client.id)
            .header("X-YouTube-Client-Version", client.version)
            .header("Origin", "https://www.youtube.com");

        if !visitor_data.is_empty() {
            req = req.header("X-Goog-Visitor-Id", visitor_data);
        }

        let resp: Value = req
            .json(&body)
            .send()
            .map_err(|e| format!("{} player request failed: {e}", client.name))?
            .error_for_status()
            .map_err(|e| format!("{} player HTTP error: {e}", client.name))?
            .json()
            .map_err(|e| format!("{} player JSON error: {e}", client.name))?;

        let status = resp["playabilityStatus"]["status"].as_str().unwrap_or("");
        if status != "OK" {
            let reason = resp["playabilityStatus"]["reason"]
                .as_str()
                .unwrap_or("Stream unavailable");
            return Err(format!("{} refused ({status}): {reason}", client.name));
        }

        Ok(resp)
    }

    /// Resolve a playable audio stream for `video_id`.
    /// Prefers visionOS HLS itag 234 (AAC-LC packed audio, immune to YouTube's 1 MiB progressive cutoff),
    /// then falls back to visionOS / iOS Producer direct MP4 AAC (itag 140 / 139).
    pub fn resolve_audio(&self, video_id: &str) -> Result<ResolvedAudio, String> {
        let vd = self.get_visitor_data();

        // 1. Primary path: VISIONOS -> HLS AAC-LC (itag 234)
        let vision_res = self.call_player(video_id, &vd, &VISIONOS);
        if let Ok(resp) = &vision_res {
            let formats = resp["streamingData"]["adaptiveFormats"]
                .as_array()
                .map(Vec::as_slice)
                .unwrap_or_default();
            let preferred_track_id = pick_original_audio_format(formats, 140)
                .and_then(|f| f["audioTrack"]["id"].as_str());

            if let Some(master_url) = resp["streamingData"]["hlsManifestUrl"].as_str() {
                if let Ok(hls) = self.resolve_hls_234(master_url, preferred_track_id) {
                    return Ok(hls);
                }
            }

            // Secondary on visionOS: direct MP4 AAC (itag 140, 139) if HLS absent
            if let Some(mp4) = pick_mp4_audio(formats, VISIONOS.ua) {
                return Ok(mp4);
            }
        }

        // 2. Fallback: IOS_PRODUCER (handles Made for Kids tracks refused by visionOS)
        let ios_resp = self
            .call_player(video_id, &vd, &IOS_PRODUCER)
            .map_err(|e2| match vision_res {
                Err(e1) => format!("{e1} (fallback: {e2})"),
                Ok(_) => e2,
            })?;
        let formats = ios_resp["streamingData"]["adaptiveFormats"]
            .as_array()
            .map(Vec::as_slice)
            .unwrap_or_default();
        if let Some(mp4) = pick_mp4_audio(formats, IOS_PRODUCER.ua) {
            return Ok(mp4);
        }

        Err("No supported AAC audio stream found for this track.".to_string())
    }

    fn resolve_hls_234(
        &self,
        master_url: &str,
        preferred_track_id: Option<&str>,
    ) -> Result<ResolvedAudio, String> {
        let master_resp = self
            .http
            .get(master_url)
            .header("User-Agent", VISIONOS.ua)
            .send()
            .map_err(|e| format!("HLS master fetch failed: {e}"))?
            .error_for_status()
            .map_err(|e| format!("HLS master HTTP error: {e}"))?;
        let master_base = master_resp.url().clone();
        let master_text = master_resp
            .text()
            .map_err(|e| format!("HLS master read failed: {e}"))?;

        let media_uri = pick_hls_audio_playlist(&master_text, "234", preferred_track_id)
            .ok_or_else(|| "No AAC-LC (234) audio rendition in HLS manifest".to_string())?;
        let media_url = master_base
            .join(&media_uri)
            .map_err(|e| format!("Invalid HLS media URL: {e}"))?;

        let media_resp = self
            .http
            .get(media_url)
            .header("User-Agent", VISIONOS.ua)
            .send()
            .map_err(|e| format!("HLS media playlist fetch failed: {e}"))?
            .error_for_status()
            .map_err(|e| format!("HLS media playlist HTTP error: {e}"))?;
        let media_base = media_resp.url().clone();
        let media_text = media_resp
            .text()
            .map_err(|e| format!("HLS media playlist read failed: {e}"))?;

        let (segments, total_sec) = parse_hls_segments(&media_base, &media_text)?;
        Ok(ResolvedAudio::Hls {
            segments,
            duration_sec: total_sec,
            user_agent: VISIONOS.ua.to_string(),
        })
    }
}

fn pick_mp4_audio(formats: &[Value], ua: &str) -> Option<ResolvedAudio> {
    for itag in [140u64, 139u64] {
        if let Some(f) = pick_original_audio_format(formats, itag) {
            if let Some(url) = f["url"].as_str() {
                let dur_ms = f["approxDurationMs"]
                    .as_str()
                    .and_then(|s| s.parse::<u64>().ok())
                    .unwrap_or(0);
                return Some(ResolvedAudio::DirectMp4 {
                    url: url.to_string(),
                    duration_sec: dur_ms as f64 / 1000.0,
                    user_agent: ua.to_string(),
                });
            }
        }
    }
    None
}

fn pick_original_audio_format(formats: &[Value], itag: u64) -> Option<&Value> {
    let mut matches = formats.iter().filter(|f| f["itag"].as_u64() == Some(itag));
    let all: Vec<&Value> = matches.by_ref().collect();
    if all.is_empty() {
        return None;
    }
    all.iter()
        .copied()
        .find(|f| f["xtags"].as_str().is_some_and(is_original_xtags))
        .or_else(|| {
            all.iter()
                .copied()
                .find(|f| f["audioTrack"]["audioIsDefault"].as_bool() == Some(true))
        })
        .or_else(|| all.first().copied())
}

fn is_original_xtags(xtags: &str) -> bool {
    const MARKER: &[u8] = b"\x05acont\x12\x08original";
    base64::engine::general_purpose::URL_SAFE_NO_PAD
        .decode(xtags.trim_end_matches('='))
        .is_ok_and(|bytes| bytes.windows(MARKER.len()).any(|w| w == MARKER))
}

pub fn pick_hls_audio_playlist(
    master: &str,
    group_id: &str,
    preferred_track_id: Option<&str>,
) -> Option<String> {
    let mut fallback_uri: Option<String> = None;
    let mut default_uri: Option<String> = None;

    for line in master.lines().map(str::trim) {
        let Some(attrs) = line.strip_prefix("#EXT-X-MEDIA:") else {
            continue;
        };
        if !attrs.contains("TYPE=AUDIO") {
            continue;
        }
        let Some(gid) = extract_m3u8_attr(attrs, "GROUP-ID") else {
            continue;
        };
        if gid != group_id {
            continue;
        }
        let Some(uri) = extract_m3u8_attr(attrs, "URI") else {
            continue;
        };

        if let Some(wanted) = preferred_track_id {
            if extract_m3u8_attr(attrs, "YT-EXT-AUDIO-CONTENT-ID").as_deref() == Some(wanted) {
                return Some(uri);
            }
        }
        if attrs.contains("DEFAULT=YES") && default_uri.is_none() {
            default_uri = Some(uri.clone());
        }
        if fallback_uri.is_none() {
            fallback_uri = Some(uri);
        }
    }

    default_uri.or(fallback_uri)
}

fn extract_m3u8_attr(attrs: &str, key: &str) -> Option<String> {
    let needle = format!("{key}=\"");
    let start = attrs.find(&needle)? + needle.len();
    let rest = &attrs[start..];
    let end = rest.find('"')?;
    let val = &rest[..end];
    if val.is_empty() {
        None
    } else {
        Some(val.to_string())
    }
}

pub fn parse_hls_segments(base: &Url, media_text: &str) -> Result<(Vec<HlsSegment>, f64), String> {
    let mut segments = Vec::new();
    let mut cursor_sec = 0.0;
    let mut pending_dur: Option<f64> = None;

    for line in media_text.lines().map(str::trim) {
        if let Some(val) = line.strip_prefix("#EXTINF:") {
            let dur = val
                .split(',')
                .next()
                .unwrap_or("0")
                .trim()
                .parse::<f64>()
                .unwrap_or(0.0);
            pending_dur = Some(if dur.is_finite() && dur >= 0.0 {
                dur
            } else {
                0.0
            });
        } else if !line.is_empty() && !line.starts_with('#') {
            let dur = pending_dur.take().unwrap_or(0.0);
            let url = base
                .join(line)
                .map_err(|e| format!("Bad HLS segment URL: {e}"))?;
            segments.push(HlsSegment {
                start_sec: cursor_sec,
                duration_sec: dur,
                url: url.into(),
            });
            cursor_sec += dur;
        }
    }

    if segments.is_empty() {
        return Err("HLS audio playlist contained no segments".to_string());
    }
    Ok((segments, cursor_sec))
}

/// Extract playable song entries from YouTube Music `WEB_REMIX` search JSON.
pub fn parse_search_tracks(resp: &Value) -> Vec<TrackInfo> {
    let mut out = Vec::new();
    let mut seen = std::collections::HashSet::new();

    let Some(tabs) = resp["contents"]["tabbedSearchResultsRenderer"]["tabs"].as_array() else {
        return out;
    };
    let tab = tabs
        .iter()
        .map(|t| &t["tabRenderer"])
        .find(|t| t["selected"].as_bool() == Some(true))
        .or_else(|| tabs.first().map(|t| &t["tabRenderer"]));

    let Some(sections) = tab
        .and_then(|t| t["content"]["sectionListRenderer"]["contents"].as_array())
    else {
        return out;
    };

    for sec in sections {
        // Music shelf rows (Songs / Videos)
        if let Some(items) = sec["musicShelfRenderer"]["contents"].as_array() {
            for item in items {
                if let Some(track) = parse_responsive_row(&item["musicResponsiveListItemRenderer"]) {
                    if seen.insert(track.video_id.clone()) {
                        out.push(track);
                    }
                }
            }
        }
        // Top result card (if unfiltered fallback was used)
        let card = &sec["musicCardShelfRenderer"];
        if let Some(vid) = card["title"]["runs"][0]["navigationEndpoint"]["watchEndpoint"]
            ["videoId"]
            .as_str()
        {
            if seen.insert(vid.to_string()) {
                let title = join_runs(&card["title"]["runs"]);
                let subtitle = join_runs(&card["subtitle"]["runs"]);
                let (artist, dur_text, dur_sec) = split_subtitle(&subtitle);
                let thumb = card["thumbnail"]["musicThumbnailRenderer"]["thumbnail"]["thumbnails"]
                    .as_array()
                    .and_then(|a| a.last())
                    .and_then(|t| t["url"].as_str())
                    .unwrap_or("")
                    .to_string();
                if !title.is_empty() {
                    out.push(TrackInfo {
                        video_id: vid.to_string(),
                        title,
                        artist,
                        duration_text: dur_text,
                        duration_sec: dur_sec,
                        thumbnail_url: thumb,
                    });
                }
            }
        }
    }

    out
}

fn parse_responsive_row(row: &Value) -> Option<TrackInfo> {
    if row.is_null() {
        return None;
    }

    // Locate videoId across playlistItemData, overlay play button, or first flex column
    let video_id = row["playlistItemData"]["videoId"]
        .as_str()
        .or_else(|| {
            row["overlay"]["musicItemThumbnailOverlayRenderer"]["content"]
                ["musicPlayButtonRenderer"]["playNavigationEndpoint"]["watchEndpoint"]["videoId"]
                .as_str()
        })
        .or_else(|| {
            row["flexColumns"][0]["musicResponsiveListItemFlexColumnRenderer"]["text"]["runs"][0]
                ["navigationEndpoint"]["watchEndpoint"]["videoId"]
                .as_str()
        })?
        .to_string();

    let cols = row["flexColumns"].as_array()?;
    let title = cols
        .first()
        .map(|c| join_runs(&c["musicResponsiveListItemFlexColumnRenderer"]["text"]["runs"]))
        .unwrap_or_default();
    if title.is_empty() {
        return None;
    }

    let subtitle = cols
        .get(1)
        .map(|c| join_runs(&c["musicResponsiveListItemFlexColumnRenderer"]["text"]["runs"]))
        .unwrap_or_default();

    let (artist, duration_text, duration_sec) = split_subtitle(&subtitle);

    let thumbnail_url = row["thumbnail"]["musicThumbnailRenderer"]["thumbnail"]["thumbnails"]
        .as_array()
        .and_then(|arr| arr.last())
        .and_then(|t| t["url"].as_str())
        .unwrap_or("")
        .to_string();

    Some(TrackInfo {
        video_id,
        title,
        artist,
        duration_text,
        duration_sec,
        thumbnail_url,
    })
}

fn join_runs(runs: &Value) -> String {
    runs.as_array()
        .map(|arr| {
            arr.iter()
                .filter_map(|r| r["text"].as_str())
                .collect::<String>()
        })
        .unwrap_or_default()
        .trim()
        .to_string()
}

fn split_subtitle(subtitle: &str) -> (String, String, u64) {
    let parts: Vec<&str> = subtitle
        .split('•')
        .map(str::trim)
        .filter(|s| !s.is_empty())
        .collect();

    let mut duration_text = String::new();
    let mut duration_sec = 0u64;
    let mut artists = Vec::new();

    for part in &parts {
        if let Some(sec) = parse_duration_text(part) {
            duration_text = (*part).to_string();
            duration_sec = sec;
        } else if !is_meta_tag(part) {
            artists.push(*part);
        }
    }

    let artist = if !artists.is_empty() {
        artists[0].to_string()
    } else {
        parts.first().copied().unwrap_or("Unknown Artist").to_string()
    };

    (artist, duration_text, duration_sec)
}

fn is_meta_tag(s: &str) -> bool {
    let low = s.to_ascii_lowercase();
    matches!(low.as_str(), "song" | "video" | "single" | "ep" | "album")
        || low.ends_with(" plays")
        || low.ends_with(" views")
}

pub fn parse_duration_text(text: &str) -> Option<u64> {
    let mut parts = text.split(':');
    let first = parts.next()?.parse::<u64>().ok()?;
    let second = parts.next()?.parse::<u64>().ok()?;
    if let Some(third) = parts.next() {
        if parts.next().is_some() {
            return None;
        }
        let third = third.parse::<u64>().ok()?;
        Some(first * 3600 + second * 60 + third)
    } else {
        Some(first * 60 + second)
    }
}

pub fn format_duration(sec: u64) -> String {
    let h = sec / 3600;
    let m = (sec % 3600) / 60;
    let s = sec % 60;
    if h > 0 {
        format!("{h}:{m:02}:{s:02}")
    } else {
        format!("{m}:{s:02}")
    }
}

pub fn extract_video_id_from_url(input: &str) -> Option<String> {
    let trimmed = input.trim();
    if let Ok(url) = Url::parse(trimmed) {
        let host = url.host_str().unwrap_or_default();
        if host.contains("youtu.be") {
            let seg = url.path_segments()?.next()?;
            if seg.len() == 11 {
                return Some(seg.to_string());
            }
        }
        if host.contains("youtube.com") {
            for (k, v) in url.query_pairs() {
                if k == "v" && v.len() == 11 {
                    return Some(v.into_owned());
                }
            }
        }
    }
    None
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_hls_audio_playlist_and_segments() {
        let master = "#EXTM3U\n\
            #EXT-X-MEDIA:URI=\"https://cdn.example/233/index.m3u8\",TYPE=AUDIO,GROUP-ID=\"233\",NAME=\"Default\"\n\
            #EXT-X-MEDIA:URI=\"https://cdn.example/234/index.m3u8\",TYPE=AUDIO,GROUP-ID=\"234\",NAME=\"Default\",DEFAULT=YES\n";
        assert_eq!(
            pick_hls_audio_playlist(master, "234", None).as_deref(),
            Some("https://cdn.example/234/index.m3u8")
        );

        let media = "#EXTM3U\n#EXTINF:7.0,\nseg0.aac\n#EXTINF:5.5,\nseg1.aac\n#EXT-X-ENDLIST\n";
        let base = Url::parse("https://cdn.example/234/index.m3u8").unwrap();
        let (segs, total) = parse_hls_segments(&base, media).unwrap();
        assert_eq!(segs.len(), 2);
        assert_eq!(segs[0].start_sec, 0.0);
        assert_eq!(segs[1].start_sec, 7.0);
        assert_eq!(segs[1].url, "https://cdn.example/234/seg1.aac");
        assert!((total - 12.5).abs() < 1e-6);
    }

    #[test]
    fn extracts_video_id_and_durations() {
        assert_eq!(
            extract_video_id_from_url("https://music.youtube.com/watch?v=kAw9xGI8vgk&si=abc").as_deref(),
            Some("kAw9xGI8vgk")
        );
        assert_eq!(
            extract_video_id_from_url("https://youtu.be/kAw9xGI8vgk").as_deref(),
            Some("kAw9xGI8vgk")
        );
        assert_eq!(parse_duration_text("3:45"), Some(225));
        assert_eq!(parse_duration_text("1:02:05"), Some(3725));
        assert_eq!(format_duration(225), "3:45");
    }

    #[test]
    #[ignore = "live network smoke test"]
    fn live_search_resolve_and_decode_first_hls_segment() {
        let client = YtmClient::new();
        let tracks = client.search_songs("lofi beats").expect("live search");
        assert!(!tracks.is_empty(), "expected search results");
        let first = &tracks[0];
        println!(
            "TRACK: '{}' by '{}' ({}) id={}",
            first.title, first.artist, first.duration_text, first.video_id
        );

        let resolved = client.resolve_audio(&first.video_id).expect("resolve audio");
        match resolved {
            ResolvedAudio::Hls {
                segments,
                duration_sec,
                user_agent,
            } => {
                println!(
                    "HLS OK: {} segments, duration={:.1}s",
                    segments.len(),
                    duration_sec
                );
                assert!(!segments.is_empty());
                let seg0 = client
                    .http()
                    .get(&segments[0].url)
                    .header("User-Agent", &user_agent)
                    .send()
                    .unwrap()
                    .error_for_status()
                    .unwrap()
                    .bytes()
                    .unwrap();

                let mut dec = crate::adts::PackedAdtsDecoder::new();
                let mut total_samples = 0usize;
                let mut peak = 0.0f32;
                let mut sr = 0u32;
                let mut ch = 0u16;
                dec.decode_segment(&seg0, |pcm| {
                    total_samples += pcm.samples.len();
                    sr = pcm.sample_rate;
                    ch = pcm.channels;
                    for &s in &pcm.samples {
                        peak = peak.max(s.abs());
                    }
                    true
                })
                .expect("decode HLS ADTS segment");
                println!(
                    "DECODED PCM: {} samples ({}ch @ {}Hz), peak={:.4}",
                    total_samples, ch, sr, peak
                );
                assert!(total_samples > 10_000, "expected substantial decoded PCM");
                assert!(sr >= 22_050);
                assert!(peak > 0.0001, "expected audible non-silent PCM");
            }
            ResolvedAudio::DirectMp4 {
                url, duration_sec, ..
            } => {
                println!("DIRECT MP4 OK: duration={:.1}s url_len={}", duration_sec, url.len());
                assert!(!url.is_empty());
            }
        }
    }
}
