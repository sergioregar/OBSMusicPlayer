use crate::player::{list_output_devices, MusicPlayerEngine, ObsPcmCallback};
use crate::updater::check_latest_release;
use crate::ytm_client::TrackInfo;
use serde::Serialize;
use std::ffi::{CStr, CString};
use std::os::raw::c_char;
use std::sync::OnceLock;

static ENGINE: OnceLock<MusicPlayerEngine> = OnceLock::new();

fn engine() -> &'static MusicPlayerEngine {
    ENGINE.get_or_init(MusicPlayerEngine::new)
}

#[derive(Serialize)]
struct Envelope<T: Serialize> {
    ok: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    data: Option<T>,
    #[serde(skip_serializing_if = "Option::is_none")]
    error: Option<String>,
}

fn to_c_string(s: String) -> *mut c_char {
    let clean = s.replace('\0', "");
    CString::new(clean)
        .unwrap_or_else(|_| CString::new("{\"ok\":false,\"error\":\"encoding error\"}").unwrap())
        .into_raw()
}

fn ok_json<T: Serialize>(data: T) -> *mut c_char {
    let env = Envelope {
        ok: true,
        data: Some(data),
        error: None,
    };
    to_c_string(serde_json::to_string(&env).unwrap_or_else(|_| "{\"ok\":true}".to_string()))
}

fn err_json(msg: impl Into<String>) -> *mut c_char {
    let env: Envelope<()> = Envelope {
        ok: false,
        data: None,
        error: Some(msg.into()),
    };
    to_c_string(serde_json::to_string(&env).unwrap_or_else(|_| "{\"ok\":false}".to_string()))
}

unsafe fn cstr_to_str(ptr: *const c_char) -> String {
    if ptr.is_null() {
        return String::new();
    }
    CStr::from_ptr(ptr).to_string_lossy().into_owned()
}

#[no_mangle]
pub extern "C" fn obsmp_init() -> bool {
    let _ = engine();
    true
}

#[no_mangle]
pub extern "C" fn obsmp_shutdown() {
    if let Some(eng) = ENGINE.get() {
        eng.set_obs_pcm_callback(None);
        eng.shutdown();
    }
}

#[no_mangle]
pub extern "C" fn obsmp_free_string(ptr: *mut c_char) {
    if !ptr.is_null() {
        unsafe {
            let _ = CString::from_raw(ptr);
        }
    }
}

#[no_mangle]
pub extern "C" fn obsmp_set_pcm_callback(cb: Option<ObsPcmCallback>) {
    engine().set_obs_pcm_callback(cb);
}

#[no_mangle]
pub extern "C" fn obsmp_search(query: *const c_char) -> *mut c_char {
    let q = unsafe { cstr_to_str(query) };
    match engine().search(&q) {
        Ok(tracks) => ok_json(tracks),
        Err(e) => err_json(e),
    }
}

#[no_mangle]
pub extern "C" fn obsmp_play_track(track_json: *const c_char) -> *mut c_char {
    let raw = unsafe { cstr_to_str(track_json) };
    match serde_json::from_str::<TrackInfo>(&raw) {
        Ok(track) => {
            engine().play_track(track);
            ok_json(true)
        }
        Err(e) => err_json(format!("Invalid track payload: {e}")),
    }
}

#[no_mangle]
pub extern "C" fn obsmp_enqueue_track(track_json: *const c_char) -> *mut c_char {
    let raw = unsafe { cstr_to_str(track_json) };
    match serde_json::from_str::<TrackInfo>(&raw) {
        Ok(track) => {
            engine().enqueue(track);
            ok_json(true)
        }
        Err(e) => err_json(format!("Invalid track payload: {e}")),
    }
}

#[no_mangle]
pub extern "C" fn obsmp_get_queue() -> *mut c_char {
    ok_json(engine().list_queue())
}

#[no_mangle]
pub extern "C" fn obsmp_queue_remove(index: usize) -> bool {
    engine().queue_remove(index)
}

#[no_mangle]
pub extern "C" fn obsmp_queue_move(from_index: usize, to_index: usize) -> bool {
    engine().queue_move(from_index, to_index)
}

#[no_mangle]
pub extern "C" fn obsmp_queue_play_index(index: usize) -> bool {
    engine().queue_play_index(index)
}

#[no_mangle]
pub extern "C" fn obsmp_queue_clear() {
    engine().queue_clear();
}

#[no_mangle]
pub extern "C" fn obsmp_toggle_pause() {
    engine().toggle_pause();
}

#[no_mangle]
pub extern "C" fn obsmp_stop() {
    engine().stop();
}

#[no_mangle]
pub extern "C" fn obsmp_next() -> bool {
    engine().next_track()
}

#[no_mangle]
pub extern "C" fn obsmp_prev() -> bool {
    engine().prev_track()
}

#[no_mangle]
pub extern "C" fn obsmp_seek(target_sec: f64) {
    engine().seek(target_sec);
}

#[no_mangle]
pub extern "C" fn obsmp_set_volume(volume: f32) {
    engine().set_volume(volume);
}

#[no_mangle]
pub extern "C" fn obsmp_set_speaker_enabled(enabled: bool) {
    engine().set_speaker_enabled(enabled);
}

#[no_mangle]
pub extern "C" fn obsmp_set_loop_mode(mode: u8) {
    engine().set_loop_mode(mode);
}

#[no_mangle]
pub extern "C" fn obsmp_list_output_devices() -> *mut c_char {
    ok_json(list_output_devices())
}

#[no_mangle]
pub extern "C" fn obsmp_set_output_device(device_name: *const c_char) {
    let name = unsafe { cstr_to_str(device_name) };
    engine().set_output_device(&name);
}

#[no_mangle]
pub extern "C" fn obsmp_get_state() -> *mut c_char {
    ok_json(engine().snapshot())
}

#[no_mangle]
pub extern "C" fn obsmp_check_update(skipped_version: *const c_char) -> *mut c_char {
    let skipped = unsafe { cstr_to_str(skipped_version) };
    match check_latest_release(&skipped) {
        Ok(res) => ok_json(res),
        Err(e) => err_json(e),
    }
}
