const init = require("./coralreefplayer.js");

var Module = null;
init().then((instance) => {
    Module = instance;
});

class Player {
    constructor() {
        this.handle = Module.create();
        this.callback = null;
    }
    release() {
        if (!this.handle) return;
        const h = this.handle;
        this.handle = null;
        this.callback = null;
        Module.destroy(h);
    }
    auth(username, password, isMD5) {
        if (!this.handle) return;
        Module.auth(this.handle, username, password, isMD5);
    }
    play(url, option, callback) {
        if (!this.handle) return;
        this.callback = callback; // avoid GC
        Module.play(this.handle, url, option, callback);
    }
    replay() {
        if (!this.handle) return;
        Module.replay(this.handle);
    }
    stop() {
        if (!this.handle) return;
        Module.stop(this.handle);
    }
}

module.exports = {
    get Transport() { return Module.Transport },
    get Format() { return Module.Format },
    get Event() { return Module.Event },
    Player: Player,
    versionCode: () => Module.version_code(),
    versionStr: () => Module.version_str(),
};
