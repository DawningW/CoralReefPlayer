import sys
import os

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
if sys.platform == "win32":
    PATH_VAR = "PATH"
elif sys.platform == "darwin":
    PATH_VAR = "DYLD_LIBRARY_PATH"
else:
    PATH_VAR = "LD_LIBRARY_PATH"
if os.name == "nt" and sys.version_info >= (3, 8):
    os.add_dll_directory(BASE_DIR)
if PATH_VAR in os.environ:
    os.environ[PATH_VAR] = BASE_DIR + os.pathsep + os.environ[PATH_VAR]
else:
    os.environ[PATH_VAR] = BASE_DIR
del BASE_DIR, PATH_VAR

from . import extension as ext

TRANS_UDP = 0
TRANS_TCP = 1

FORMAT_YUV420P = 0
FORMAT_NV12 = 1
FORMAT_NV21 = 2
FORMAT_RGB24 = 3
FORMAT_BGR24 = 4
FORMAT_ARGB32 = 5
FORMAT_RGBA32 = 6
FORMAT_ABGR32 = 7
FORMAT_BGRA32 = 8
FORMAT_U8 = 0
FORMAT_S16 = 1
FORMAT_S32 = 2
FORMAT_F32 = 3

EVENT_NEW_FRAME = 0
EVENT_ERROR = 1
EVENT_START = 2
EVENT_PLAYING = 3
EVENT_END = 4
EVENT_STOP = 5
EVENT_NEW_AUDIO = 6
EVENT_VIDEO_EXTRADATA = 7
EVENT_AUDIO_EXTRADATA = 8

class Player():
    def __init__(self):
        self.handle = ext.create()
        self.callback = None

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc_val, exc_tb):
        self.release()
        return False

    def __del__(self):
        try:
            self.release()
        except Exception:
            pass

    def release(self):
        handle = getattr(self, "handle", None)
        if handle is not None:
            self.handle = None
            self.callback = None
            if ext is not None:
                ext.destroy(handle)

    def auth(self, username, password, is_md5):
        if self.handle is None:
            return
        ext.auth(self.handle, username, password, is_md5)

    def play(self, url, option, callback):
        if self.handle is None:
            return
        self.callback = callback
        ext.play(self.handle, url, option, callback)

    def replay(self):
        if self.handle is None:
            return
        ext.replay(self.handle)

    def stop(self):
        if self.handle is None:
            return
        ext.stop(self.handle)

version_code = ext.version_code
version_str = ext.version_str

__version__ = version_str()
