import Foundation
import CoralReefPlayerIOS

public enum Transport : Int32 {
    case UDP = 0
    case TCP = 1
}

public enum VideoFormat : Int32 {
    case YUV420P = 0
    case NV12 = 1
    case NV21 = 2
    case RGB24 = 3
    case BGR24 = 4
    case ARGB32 = 5
    case RGBA32 = 6
    case ABGR32 = 7
    case BGRA32 = 8
}

public enum AudioFormat : Int32 {
    case U8 = 0
    case S16 = 1
    case S32 = 2
    case F32 = 3
}

public enum Event : Int32 {
    case NEW_FRAME = 0
    case ERROR = 1
    case START = 2
    case PLAYING = 3
    case END = 4
    case STOP = 5
    case NEW_AUDIO = 6
    case VIDEO_EXTRADATA = 7
    case AUDIO_EXTRADATA = 8
}

public struct Option {
    public var transport: Transport
    public var width: Int
    public var height: Int
    public var videoFormat: VideoFormat
    public var hwDevice: String
    public var enableAudio: Bool
    public var sampleRate: Int
    public var channels: Int
    public var audioFormat: AudioFormat
    public var timeout: Int64
    
    public init(transport: Transport = .UDP, width: Int = 0, height: Int = 0, videoFormat: VideoFormat = .YUV420P, hwDevice: String = "",
        enableAudio: Bool = false, sampleRate: Int = 0, channels: Int = 0, audioFormat: AudioFormat = .U8, timeout: Int64 = 0) {
        self.transport = transport
        self.width = width
        self.height = height
        self.videoFormat = videoFormat
        self.hwDevice = hwDevice
        self.enableAudio = enableAudio
        self.sampleRate = sampleRate
        self.channels = channels
        self.audioFormat = audioFormat
        self.timeout = timeout
    }
}

public struct Frame {
    public var width: Int = 0
    public var height: Int = 0
    public var sampleRate: Int = 0
    public var channels: Int = 0
    public var format: Int32
    public var data: [UnsafeBufferPointer<UInt8>]
    public var stride: [Int]
    public var pts: UInt64
}

private final class CallbackBox {
    private let lock = NSLock()
    private var isActive = true
    private var callback: (Event, Any) -> Void = { _, _ in }

    func setCallback(_ cb: @escaping (Event, Any) -> Void) {
        lock.lock()
        callback = cb
        isActive = true
        lock.unlock()
    }

    func deactivate() {
        lock.lock()
        isActive = false
        callback = { _, _ in }
        lock.unlock()
    }

    func invoke(_ event: Event, _ data: Any) {
        lock.lock()
        let active = isActive
        let cb = callback
        lock.unlock()
        if active {
            cb(event, data)
        }
    }
}

private func makeBufferPointer(_ ptr: UnsafeMutablePointer<UInt8>?, count: Int) -> UnsafeBufferPointer<UInt8> {
    guard let ptr = ptr, count > 0 else {
        return UnsafeBufferPointer(start: nil, count: 0)
    }
    return UnsafeBufferPointer(start: ptr, count: count)
}

private func swift_callback(event: Int32, data: UnsafeMutableRawPointer?, userData: UnsafeMutableRawPointer?) {
    guard let userData = userData, let ee = Event(rawValue: event) else {
        return
    }
    let box = Unmanaged<CallbackBox>.fromOpaque(userData).takeUnretainedValue()
    if ee == Event.NEW_FRAME {
        guard let data = data else { return }
        let cframe = data.bindMemory(to: CoralReefPlayerIOS.Frame.self, capacity: 1).pointee
        let h = Int(cframe.height)
        let halfH = h / 2
        let frame = Frame(
            width: Int(cframe.width),
            height: h,
            format: cframe.format,
            data: [
                makeBufferPointer(cframe.data.0, count: h > 0 && cframe.stride.0 > 0 ? Int(cframe.stride.0) * h : 0),
                makeBufferPointer(cframe.data.1, count: halfH > 0 && cframe.stride.1 > 0 ? Int(cframe.stride.1) * halfH : 0),
                makeBufferPointer(cframe.data.2, count: halfH > 0 && cframe.stride.2 > 0 ? Int(cframe.stride.2) * halfH : 0),
                makeBufferPointer(cframe.data.3, count: halfH > 0 && cframe.stride.3 > 0 ? Int(cframe.stride.3) * halfH : 0)
            ],
            stride: [Int(cframe.stride.0), Int(cframe.stride.1), Int(cframe.stride.2), Int(cframe.stride.3)],
            pts: cframe.pts
        )
        box.invoke(ee, frame)
    } else if ee == Event.NEW_AUDIO {
        guard let data = data else { return }
        let cframe = data.bindMemory(to: CoralReefPlayerIOS.Frame.self, capacity: 1).pointee
        let frame = Frame(
            sampleRate: Int(cframe.sample_rate),
            channels: Int(cframe.channels),
            format: cframe.format,
            data: [
                makeBufferPointer(cframe.data.0, count: cframe.stride.0 > 0 ? Int(cframe.stride.0) : 0),
            ],
            stride: [Int(cframe.stride.0)],
            pts: cframe.pts
        )
        box.invoke(ee, frame)
    } else if ee == Event.VIDEO_EXTRADATA || ee == Event.AUDIO_EXTRADATA {
        guard let data = data else { return }
        let ced = data.bindMemory(to: CoralReefPlayerIOS.ExtraData.self, capacity: 1).pointee
        let ed: [UInt8] = (ced.data == nil || ced.size <= 0) ? [] : Array(UnsafeBufferPointer(start: ced.data, count: Int(ced.size)))
        box.invoke(ee, ed)
    } else {
        box.invoke(ee, data == nil ? 0 : Int(bitPattern: data!))
    }
}

public class Player {

    var handle: crp_handle?
    private let callbackBox = CallbackBox()
    private var userDataPtr: UnsafeMutableRawPointer?

    public init() {
        handle = crp_create()
    }

    deinit {
        callbackBox.deactivate()
        if let handle = handle {
            crp_destroy(handle)
            self.handle = nil
        }
        if let ptr = userDataPtr {
            Unmanaged<CallbackBox>.fromOpaque(ptr).release()
            userDataPtr = nil
        }
    }

    public func auth(username: String, password: String, isMd5: Bool) {
        guard let handle = handle else { return }
        crp_auth(handle, username, password, isMd5)
    }

    public func play(url: String, option: Option, callback: @escaping (Event, Any) -> Void) {
        guard let handle = handle else { return }
        crp_stop(handle)
        if let ptr = userDataPtr {
            Unmanaged<CallbackBox>.fromOpaque(ptr).release()
            userDataPtr = nil
        }
        var opt = CoralReefPlayerIOS.Option(
            transport: option.transport.rawValue,
            video: CoralReefPlayerIOS.Option.__Unnamed_struct_video(
                width: Int32(option.width),
                height: Int32(option.height),
                format: option.videoFormat.rawValue,
                hw_device: (0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)
            ),
            enable_audio: option.enableAudio,
            audio: CoralReefPlayerIOS.Option.__Unnamed_struct_audio(
                sample_rate: Int32(option.sampleRate),
                channels: Int32(option.channels),
                format: option.audioFormat.rawValue
            ),
            timeout: option.timeout
        )
        option.hwDevice.withCString { hw_device in
            withUnsafeMutablePointer(to: &opt.video.hw_device) { ptr in
                ptr.withMemoryRebound(to: CChar.self, capacity: 32) { charPtr in
                    _ = strncpy(charPtr, hw_device, 31)
                    charPtr[31] = 0
                }
            }
        }
        callbackBox.setCallback(callback)
        let retainedPtr = Unmanaged.passRetained(callbackBox).toOpaque()
        userDataPtr = retainedPtr
        withUnsafeMutablePointer(to: &opt) { ptr in
            crp_play(handle, url, ptr, swift_callback, retainedPtr)
        }
    }

    public func replay() {
        guard let handle = handle else { return }
        crp_replay(handle)
    }

    public func stop() {
        guard let handle = handle else { return }
        crp_stop(handle)
    }
}

public func versionCode() -> Int {
    return Int(crp_version_code())
}

public func versionStr() -> String {
    return String(cString: crp_version_str())
}

