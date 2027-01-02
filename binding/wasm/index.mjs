import init from "./coralreefplayer.js"

const Module = await init()

const Transport = Module.Transport
const Format = Module.Format
const Event = Module.Event

class Player {
    constructor() {
        this.handle = Module.create()
        this.callback = null
    }
    release() {
        if (!this.handle) return
        const h = this.handle
        this.handle = null
        this.callback = null
        Module.destroy(h)
    }
    auth(username, password, isMD5) {
        if (!this.handle) return
        Module.auth(this.handle, username, password, isMD5)
    }
    play(url, option, callback) {
        if (!this.handle) return
        this.callback = callback // avoid GC
        Module.play(this.handle, url, option, callback)
    }
    replay() {
        if (!this.handle) return
        Module.replay(this.handle)
    }
    stop() {
        if (!this.handle) return
        Module.stop(this.handle)
    }
}

function versionCode() {
    return Module.version_code()
}

function versionStr() {
    return Module.version_str()
}

export { Transport, Format, Event, Player, versionCode, versionStr }
