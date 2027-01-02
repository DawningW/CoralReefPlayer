const path = require('path');
const root = path.resolve(__dirname, '..');
const PATH_VAR = function() {
    if (process.platform === 'win32') {
        return 'PATH';
    } else if (process.platform === 'darwin') {
        return 'DYLD_LIBRARY_PATH';
    } else {
        return 'LD_LIBRARY_PATH';
    }
}();
const prebuildsDir = path.resolve(root, 'prebuilds');
process.env[PATH_VAR] = process.env[PATH_VAR]
    ? `${process.env[PATH_VAR]}${path.delimiter}${prebuildsDir}`
    : prebuildsDir;

const addon = require('node-gyp-build')(root);

const Transport = {
    UDP: 0,
    TCP: 1,
}

const Format = {
    YUV420P: 0,
    NV12: 1,
    NV21: 2,
    RGB24: 3,
    BGR24: 4,
    ARGB32: 5,
    RGBA32: 6,
    ABGR32: 7,
    BGRA32: 8,

    U8: 0,
    S16: 1,
    S32: 2,
    F32: 3,
}

const Event = {
    NEW_FRAME: 0,
    ERROR: 1,
    START: 2,
    PLAYING: 3,
    END: 4,
    STOP: 5,
    NEW_AUDIO: 6,
    VIDEO_EXTRADATA: 7,
    AUDIO_EXTRADATA: 8,
}

class Player {
    constructor() {
        this.handle = addon.create()
        this.callback = null
    }
    release() {
        if (!this.handle) return
        const handle = this.handle
        this.handle = null
        this.callback = null
        addon.destroy(handle)
    }
    auth(username, password, isMD5) {
        if (!this.handle) return
        addon.auth(this.handle, username, password, isMD5)
    }
    play(url, option, callback) {
        if (!this.handle) return
        this.callback = callback // avoid GC
        addon.play(this.handle, url, option, callback)
    }
    replay() {
        if (!this.handle) return
        addon.replay(this.handle)
    }
    stop() {
        if (!this.handle) return
        addon.stop(this.handle)
    }
}

module.exports = {
    Transport,
    Format,
    Event,
    Player,
    versionCode: addon.versionCode,
    versionStr: addon.versionStr,
}
