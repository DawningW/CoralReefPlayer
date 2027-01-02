use ::std::os::raw::{c_char, c_int, c_uchar, c_longlong, c_ulonglong, c_void};
use ::std::ffi::{CStr, CString};

#[repr(C)]
#[derive(Copy, Clone)]
struct COption {
    transport: c_int,
    video_width: c_int,
    video_height: c_int,
    video_format: c_int,
    hw_device: [c_char; 32],
    enable_audio: bool,
    audio_sample_rate: c_int,
    audio_channels: c_int,
    audio_format: c_int,
    timeout: c_longlong,
}

#[repr(C)]
#[derive(Copy, Clone)]
struct CFrame {
    width: c_int,
    height: c_int,
    format: c_int,
    data: [*mut c_uchar; 4usize],
    stride: [c_int; 4usize],
    pts: c_ulonglong,
}

#[repr(C)]
#[derive(Copy, Clone)]
struct CExtraData {
    data: *mut c_uchar,
    size: c_int,
}

#[allow(non_camel_case_types)]
type crp_handle = *mut c_void;
#[allow(non_camel_case_types)]
type crp_callback = extern "C" fn(event: c_int, data: *mut c_void, user_data: *mut c_void);

extern "C" {
    fn crp_create() -> crp_handle;
    fn crp_destroy(handle: crp_handle);
    fn crp_auth(handle: crp_handle, username: *const c_char, password: *const c_char, is_md5: bool);
    fn crp_play(handle: crp_handle, url: *const c_char, option: *mut COption, callback: crp_callback, user_data: *mut c_void);
    fn crp_replay(handle: crp_handle);
    fn crp_stop(handle: crp_handle);
    fn crp_version_code() -> c_int;
    fn crp_version_str() -> *const c_char;
}

#[repr(i32)]
#[derive(PartialEq, Clone, Copy, Default)]
pub enum Transport {
    #[default]
    UDP = 0,
    TCP = 1,
}

#[repr(i32)]
#[derive(PartialEq, Clone, Copy, Default)]
pub enum VideoFormat {
    #[default]
    YUV420P = 0,
    NV12 = 1,
    NV21 = 2,
    RGB24 = 3,
    BGR24 = 4,
    ARGB32 = 5,
    RGBA32 = 6,
    ABGR32 = 7,
    BGRA32 = 8,
}

impl TryFrom<c_int> for VideoFormat {
    type Error = ();

    fn try_from(value: c_int) -> Result<Self, ()> {
        match value {
            0 => Ok(VideoFormat::YUV420P),
            1 => Ok(VideoFormat::NV12),
            2 => Ok(VideoFormat::NV21),
            3 => Ok(VideoFormat::RGB24),
            4 => Ok(VideoFormat::BGR24),
            5 => Ok(VideoFormat::ARGB32),
            6 => Ok(VideoFormat::RGBA32),
            7 => Ok(VideoFormat::ABGR32),
            8 => Ok(VideoFormat::BGRA32),
            _ => Err(()),
        }
    }
}

#[repr(i32)]
#[derive(PartialEq, Clone, Copy, Default)]
pub enum AudioFormat {
    #[default]
    U8 = 0,
    S16 = 1,
    S32 = 2,
    F32 = 3,
}

impl TryFrom<c_int> for AudioFormat {
    type Error = ();

    fn try_from(value: c_int) -> Result<Self, ()> {
        match value {
            0 => Ok(AudioFormat::U8),
            1 => Ok(AudioFormat::S16),
            2 => Ok(AudioFormat::S32),
            3 => Ok(AudioFormat::F32),
            _ => Err(()),
        }
    }
}

#[derive(PartialEq, Clone, Copy)]
pub enum Format {
    Video(VideoFormat),
    Audio(AudioFormat),
}

#[repr(i32)]
#[derive(PartialEq, Clone, Copy)]
pub enum Event {
    NewFrame = 0,
    Error = 1,
    Start = 2,
    Playing = 3,
    End = 4,
    Stop = 5,
    NewAudio = 6,
    VideoExtraData = 7,
    AudioExtraData = 8,
}

impl TryFrom<c_int> for Event {
    type Error = ();

    fn try_from(value: c_int) -> Result<Self, ()> {
        match value {
            0 => Ok(Event::NewFrame),
            1 => Ok(Event::Error),
            2 => Ok(Event::Start),
            3 => Ok(Event::Playing),
            4 => Ok(Event::End),
            5 => Ok(Event::Stop),
            6 => Ok(Event::NewAudio),
            7 => Ok(Event::VideoExtraData),
            8 => Ok(Event::AudioExtraData),
            _ => Err(()),
        }
    }
}

#[derive(Default)]
pub struct Option {
    pub transport: Transport,
    pub width: i32,
    pub height: i32,
    pub video_format: VideoFormat,
    pub hw_device: String,
    pub enable_audio: bool,
    pub sample_rate: i32,
    pub channels: i32,
    pub audio_format: AudioFormat,
    pub timeout: i64,
}

pub struct Frame {
    pub width: i32,
    pub height: i32,
    pub sample_rate: i32,
    pub channels: i32,
    pub format: Format,
    pub data: [Box<[u8]>; 4],
    pub stride: [i32; 4],
    pub pts: u64,
}

pub enum Data {
    EventCode(i64),
    Frame(Frame),
    ExtraData(Box<[u8]>),
}

type CallbackFn = Box<dyn Fn(Event, Data) + Send + Sync>;

pub struct Player {
    handle: crp_handle,
    callback_ptr: *mut CallbackFn,
}

fn copy_c_bytes(ptr: *const c_uchar, size: isize) -> Box<[u8]> {
    if ptr.is_null() || size <= 0 {
        Box::new([])
    } else {
        unsafe { ::std::slice::from_raw_parts(ptr, size as usize) }
            .to_vec()
            .into_boxed_slice()
    }
}

fn plane_byte_size(stride: c_int, height: c_int, div: c_int) -> isize {
    if stride <= 0 || height <= 0 {
        return 0;
    }
    let plane_height = (height as isize) / (div as isize);
    (stride as isize).checked_mul(plane_height).unwrap_or(0)
}

extern "C" fn rust_callback(event: c_int, data: *mut c_void, user_data: *mut c_void) {
    if user_data.is_null() {
        return;
    }
    let _ = ::std::panic::catch_unwind(::std::panic::AssertUnwindSafe(|| {
        let callback = unsafe { &*(user_data as *const CallbackFn) };
        let ee = match Event::try_from(event) {
            Ok(ev) => ev,
            Err(()) => return,
        };
        if ee == Event::NewFrame {
            if data.is_null() {
                return;
            }
            let cframe = unsafe { &*(data as *const CFrame) };
            let fmt = match VideoFormat::try_from(cframe.format) {
                Ok(f) => f,
                Err(()) => return,
            };
            let frame = Frame {
                width: cframe.width,
                height: cframe.height,
                sample_rate: 0,
                channels: 0,
                format: Format::Video(fmt),
                data: [
                    copy_c_bytes(cframe.data[0], plane_byte_size(cframe.stride[0], cframe.height, 1)),
                    copy_c_bytes(cframe.data[1], plane_byte_size(cframe.stride[1], cframe.height, 2)),
                    copy_c_bytes(cframe.data[2], plane_byte_size(cframe.stride[2], cframe.height, 2)),
                    copy_c_bytes(cframe.data[3], plane_byte_size(cframe.stride[3], cframe.height, 2)),
                ],
                stride: cframe.stride,
                pts: cframe.pts,
            };
            callback(ee, Data::Frame(frame));
        } else if ee == Event::NewAudio {
            if data.is_null() {
                return;
            }
            let cframe = unsafe { &*(data as *const CFrame) };
            let fmt = match AudioFormat::try_from(cframe.format) {
                Ok(f) => f,
                Err(()) => return,
            };
            let frame = Frame {
                width: 0,
                height: 0,
                sample_rate: cframe.width,
                channels: cframe.height,
                format: Format::Audio(fmt),
                data: [
                    copy_c_bytes(cframe.data[0], cframe.stride[0] as isize),
                    Box::new([]),
                    Box::new([]),
                    Box::new([]),
                ],
                stride: cframe.stride,
                pts: cframe.pts,
            };
            callback(ee, Data::Frame(frame));
        } else if ee == Event::VideoExtraData || ee == Event::AudioExtraData {
            if data.is_null() {
                return;
            }
            let ced = unsafe { &*(data as *const CExtraData) };
            callback(ee, Data::ExtraData(copy_c_bytes(ced.data, ced.size as isize)));
        } else {
            callback(ee, Data::EventCode(data as isize as i64));
        }
    }));
}

impl Default for Player {
    fn default() -> Self {
        Self::new()
    }
}

impl Drop for Player {
    fn drop(&mut self) {
        self.destroy();
    }
}

impl Player {
    pub fn new() -> Player {
        Player {
            handle: unsafe { crp_create() },
            callback_ptr: ::std::ptr::null_mut(),
        }
    }

    pub fn destroy(&mut self) {
        let handle = ::std::mem::replace(&mut self.handle, ::std::ptr::null_mut());
        if !handle.is_null() {
            unsafe { crp_destroy(handle) };
        }
        let ptr = ::std::mem::replace(&mut self.callback_ptr, ::std::ptr::null_mut());
        if !ptr.is_null() {
            unsafe { drop(Box::from_raw(ptr)) };
        }
    }

    pub fn auth(&self, username: &str, password: &str, is_md5: bool) {
        if self.handle.is_null() {
            return;
        }
        let username = CString::new(username).unwrap();
        let password = CString::new(password).unwrap();
        unsafe { crp_auth(self.handle, username.as_ptr(), password.as_ptr(), is_md5) }
    }

    pub fn play<F>(&mut self, url: &str, option: &Option, callback: F)
    where
        F: Fn(Event, Data) + Send + Sync + 'static,
    {
        if self.handle.is_null() {
            return;
        }
        let url = CString::new(url).unwrap();
        let mut opt = COption {
            transport: option.transport as c_int,
            video_width: option.width,
            video_height: option.height,
            video_format: option.video_format as c_int,
            hw_device: {
                let mut hw_device = [0 as c_char; 32];
                let bytes = option.hw_device.as_bytes();
                let len = bytes.len().min(hw_device.len() - 1);
                for i in 0..len {
                    hw_device[i] = bytes[i] as c_char;
                }
                hw_device
            },
            enable_audio: option.enable_audio,
            audio_sample_rate: option.sample_rate,
            audio_channels: option.channels,
            audio_format: option.audio_format as c_int,
            timeout: option.timeout,
        };
        unsafe { crp_stop(self.handle) };
        let ptr = ::std::mem::replace(&mut self.callback_ptr, ::std::ptr::null_mut());
        if !ptr.is_null() {
            unsafe { drop(Box::from_raw(ptr)) };
        }
        let boxed: Box<CallbackFn> = Box::new(Box::new(callback));
        let cb_ptr = Box::into_raw(boxed);
        self.callback_ptr = cb_ptr;
        unsafe {
            crp_play(
                self.handle,
                url.as_ptr(),
                &mut opt as *mut COption,
                rust_callback,
                cb_ptr as *mut c_void,
            );
        }
    }

    pub fn replay(&self) {
        if self.handle.is_null() {
            return;
        }
        unsafe { crp_replay(self.handle) }
    }

    pub fn stop(&self) {
        if self.handle.is_null() {
            return;
        }
        unsafe { crp_stop(self.handle) }
    }
}

pub fn version_code() -> i32 {
    unsafe { crp_version_code() }
}

pub fn version_str() -> String {
    let cstr = unsafe { CStr::from_ptr(crp_version_str()) };
    String::from_utf8_lossy(cstr.to_bytes()).to_string()
}
