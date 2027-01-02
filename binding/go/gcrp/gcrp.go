package gcrp

/*
#cgo CFLAGS: -I${SRCDIR}
#cgo LDFLAGS: -L${SRCDIR} -lCoralReefPlayer
#cgo linux LDFLAGS: -Wl,-rpath,${SRCDIR} -Wl,-rpath,$ORIGIN
#cgo darwin LDFLAGS: -Wl,-rpath,${SRCDIR}
#include <stdlib.h>
#include <stdint.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
static uint64_t crp_go_tid(void) {
	return (uint64_t)GetCurrentThreadId();
}
#else
#include <pthread.h>
static uint64_t crp_go_tid(void) {
	return (uint64_t)(uintptr_t)pthread_self();
}
#endif
#include "coralreefplayer.h"
extern void goCallback(int, void*, void*);
static void crp_play_go(crp_handle handle, const char* url, struct Option* option, uintptr_t user_data) {
	crp_play(handle, url, option, user_data ? goCallback : NULL, (void*)user_data);
}
static int frame_get_width(struct Frame* frame) { return frame->width; }
static int frame_get_height(struct Frame* frame) { return frame->height; }
static int frame_get_sample_rate(struct Frame* frame) { return frame->sample_rate; }
static int frame_get_channels(struct Frame* frame) { return frame->channels; }
*/
import "C"
import (
	"math"
	"runtime"
	"runtime/cgo"
	"sync"
	"unsafe"
)

type Transport int

const (
	TRANS_UDP Transport = iota
	TRANS_TCP
)

type Format int

const (
	FORMAT_YUV420P Format = iota
	FORMAT_NV12
	FORMAT_NV21
	FORMAT_RGB24
	FORMAT_BGR24
	FORMAT_ARGB32
	FORMAT_RGBA32
	FORMAT_ABGR32
	FORMAT_BGRA32
)

const (
	FORMAT_U8 Format = iota
	FORMAT_S16
	FORMAT_S32
	FORMAT_F32
)

type Event int

const (
	EVENT_NEW_FRAME Event = iota
	EVENT_ERROR
	EVENT_START
	EVENT_PLAYING
	EVENT_END
	EVENT_STOP
	EVENT_NEW_AUDIO
	EVENT_VIDEO_EXTRADATA
	EVENT_AUDIO_EXTRADATA
)

type Option struct {
	Transport   Transport
	Width       int
	Height      int
	VideoFormat Format
	HWDevice    string
	EnableAudio bool
	SampleRate  int
	Channels    int
	AudioFormat Format
	Timeout     int64
}

type Frame struct {
	Width      int
	Height     int
	SampleRate int
	Channels   int
	Format     Format
	Data       [4][]byte
	Stride     [4]int
	PTS        uint64
}

type Callback interface {
	OnEvent(event Event, data any)
	OnFrame(isAudio bool, frame Frame)
}

type callbackBox struct {
	mu           sync.RWMutex
	cb           Callback
	callbackTids []uint64
}

func (b *callbackBox) get() Callback {
	b.mu.RLock()
	cb := b.cb
	b.mu.RUnlock()
	return cb
}

func (b *callbackBox) set(cb Callback) {
	b.mu.Lock()
	b.cb = cb
	b.mu.Unlock()
}

func (b *callbackBox) enter(tid uint64) {
	b.mu.Lock()
	b.callbackTids = append(b.callbackTids, tid)
	b.mu.Unlock()
}

func (b *callbackBox) leave(tid uint64) {
	b.mu.Lock()
	for i := len(b.callbackTids) - 1; i >= 0; i-- {
		if b.callbackTids[i] == tid {
			b.callbackTids = append(b.callbackTids[:i], b.callbackTids[i+1:]...)
			break
		}
	}
	b.mu.Unlock()
}

func (b *callbackBox) hasTid(tid uint64) bool {
	b.mu.RLock()
	defer b.mu.RUnlock()
	for _, t := range b.callbackTids {
		if t == tid {
			return true
		}
	}
	return false
}

func containsTid(tids []uint64, tid uint64) bool {
	for _, t := range tids {
		if t == tid {
			return true
		}
	}
	return false
}

type Player struct {
	mu            sync.Mutex
	handle        C.crp_handle
	cbBox         *callbackBox
	cbHandle      cgo.Handle
	hasCb         bool
	activeTids    []uint64
	destroyed     bool
	handleClaimed bool
	destroyDone   bool
	destroyTid    uint64
	doneCh        chan struct{}
	destroyDoneCh chan struct{}
}

func safeGoBytes(ptr *C.uint8_t, size C.int) []byte {
	if ptr == nil || size <= 0 {
		return nil
	}
	return C.GoBytes(unsafe.Pointer(ptr), size)
}

func safePlaneBytes(ptr *C.uint8_t, stride C.int, height C.int, div C.int) []byte {
	if ptr == nil || stride <= 0 || height <= 0 {
		return nil
	}
	h := int64(height) / int64(div)
	size := int64(stride) * h
	if size <= 0 || size > math.MaxInt32 {
		return nil
	}
	return C.GoBytes(unsafe.Pointer(ptr), C.int(size))
}

//export goCallback
func goCallback(event C.int, data unsafe.Pointer, userData unsafe.Pointer) {
	if userData == nil {
		return
	}
	h := cgo.Handle(uintptr(userData))
	box, ok := h.Value().(*callbackBox)
	if !ok || box == nil {
		return
	}
	cb := box.get()
	if cb == nil {
		return
	}
	tid := uint64(C.crp_go_tid())
	box.enter(tid)
	defer box.leave(tid)
	ev := Event(event)
	if ev == EVENT_NEW_FRAME {
		if data == nil {
			return
		}
		frame := (*C.struct_Frame)(data)
		height := C.frame_get_height(frame)
		cb.OnFrame(false, Frame{
			Width:  int(C.frame_get_width(frame)),
			Height: int(height),
			Format: Format(frame.format),
			Data: [4][]byte{
				safePlaneBytes(frame.data[0], frame.stride[0], height, 1),
				safePlaneBytes(frame.data[1], frame.stride[1], height, 2),
				safePlaneBytes(frame.data[2], frame.stride[2], height, 2),
				safePlaneBytes(frame.data[3], frame.stride[3], height, 2),
			},
			Stride: [4]int{int(frame.stride[0]), int(frame.stride[1]), int(frame.stride[2]), int(frame.stride[3])},
			PTS:    uint64(frame.pts),
		})
	} else if ev == EVENT_NEW_AUDIO {
		if data == nil {
			return
		}
		frame := (*C.struct_Frame)(data)
		cb.OnFrame(true, Frame{
			SampleRate: int(C.frame_get_sample_rate(frame)),
			Channels:   int(C.frame_get_channels(frame)),
			Format:     Format(frame.format),
			Data: [4][]byte{
				safeGoBytes(frame.data[0], frame.stride[0]),
				nil,
				nil,
				nil,
			},
			Stride: [4]int{int(frame.stride[0]), int(frame.stride[1]), int(frame.stride[2]), int(frame.stride[3])},
			PTS:    uint64(frame.pts),
		})
	} else if ev == EVENT_VIDEO_EXTRADATA || ev == EVENT_AUDIO_EXTRADATA {
		var extra []byte
		if data != nil {
			ed := (*C.struct_ExtraData)(data)
			extra = safeGoBytes(ed.data, ed.size)
		}
		cb.OnEvent(ev, extra)
	} else {
		cb.OnEvent(ev, int64(uintptr(data)))
	}
}

func Create() *Player {
	return &Player{
		handle: C.crp_create(),
		cbBox:  &callbackBox{},
	}
}

func (player *Player) claimDestroyLocked(tid uint64) (C.crp_handle, *callbackBox, cgo.Handle, bool) {
	player.handleClaimed = true
	player.destroyTid = tid
	handle := player.handle
	player.handle = nil
	cbBox := player.cbBox
	cbHandle := player.cbHandle
	hasCb := player.hasCb
	player.hasCb = false
	return handle, cbBox, cbHandle, hasCb
}

func (player *Player) runDestroy(handle C.crp_handle, cbBox *callbackBox, cbHandle cgo.Handle, hasCb bool) {
	defer func() {
		player.mu.Lock()
		player.cbBox = nil
		player.destroyDone = true
		if player.destroyDoneCh != nil {
			close(player.destroyDoneCh)
			player.destroyDoneCh = nil
		}
		player.mu.Unlock()
	}()
	if handle != nil {
		C.crp_destroy(handle)
	}
	if cbBox != nil {
		cbBox.set(nil)
	}
	if hasCb {
		cbHandle.Delete()
	}
}

func (player *Player) acquireHandle() (C.crp_handle, uint64) {
	if player == nil {
		return nil, 0
	}
	runtime.LockOSThread()
	tid := uint64(C.crp_go_tid())
	player.mu.Lock()
	if player.destroyed || player.handle == nil {
		player.mu.Unlock()
		runtime.UnlockOSThread()
		return nil, 0
	}
	handle := player.handle
	player.activeTids = append(player.activeTids, tid)
	player.mu.Unlock()
	return handle, tid
}

func (player *Player) releaseHandle(tid uint64) {
	var (
		handle        C.crp_handle
		cbBox         *callbackBox
		cbHandle      cgo.Handle
		hasCb         bool
		shouldDestroy bool
	)
	player.mu.Lock()
	for i := len(player.activeTids) - 1; i >= 0; i-- {
		if player.activeTids[i] == tid {
			player.activeTids = append(player.activeTids[:i], player.activeTids[i+1:]...)
			break
		}
	}
	if len(player.activeTids) == 0 && player.destroyed {
		if !player.handleClaimed {
			handle, cbBox, cbHandle, hasCb = player.claimDestroyLocked(tid)
			shouldDestroy = true
		}
		if player.doneCh != nil {
			close(player.doneCh)
			player.doneCh = nil
		}
	}
	player.mu.Unlock()

	if shouldDestroy {
		player.runDestroy(handle, cbBox, cbHandle, hasCb)
	}
	runtime.UnlockOSThread()
}

func (player *Player) Destroy() {
	if player == nil {
		return
	}
	runtime.LockOSThread()
	tid := uint64(C.crp_go_tid())
	player.mu.Lock()
	player.destroyed = true
	inActive := containsTid(player.activeTids, tid)
	inCallback := player.cbBox != nil && player.cbBox.hasTid(tid)
	if inActive || (inCallback && len(player.activeTids) > 0) {
		// Re-entrant Destroy() from an active native call (e.g. EVENT_STOP) or a
		// callback racing with Stop()/Play(): suppress further callbacks and defer
		// C.crp_destroy until activeTids drains to 0 in releaseHandle().
		if player.cbBox != nil {
			player.cbBox.set(nil)
		}
		player.mu.Unlock()
		runtime.UnlockOSThread()
		return
	}
	if player.handleClaimed {
		if player.destroyDone || player.destroyTid == tid || inCallback {
			player.mu.Unlock()
			runtime.UnlockOSThread()
			return
		}
		runtime.UnlockOSThread()
		for !player.destroyDone {
			if player.destroyDoneCh == nil {
				player.destroyDoneCh = make(chan struct{})
			}
			ch := player.destroyDoneCh
			player.mu.Unlock()
			<-ch
			player.mu.Lock()
		}
		player.mu.Unlock()
		return
	}
	runtime.UnlockOSThread()

	for len(player.activeTids) > 0 {
		if player.doneCh == nil {
			player.doneCh = make(chan struct{})
		}
		ch := player.doneCh
		player.mu.Unlock()
		<-ch
		player.mu.Lock()
	}
	if player.handleClaimed {
		for !player.destroyDone {
			if player.destroyDoneCh == nil {
				player.destroyDoneCh = make(chan struct{})
			}
			ch := player.destroyDoneCh
			player.mu.Unlock()
			<-ch
			player.mu.Lock()
		}
		player.mu.Unlock()
		return
	}
	runtime.LockOSThread()
	destroyTid := uint64(C.crp_go_tid())
	handle, cbBox, cbHandle, hasCb := player.claimDestroyLocked(destroyTid)
	player.mu.Unlock()

	player.runDestroy(handle, cbBox, cbHandle, hasCb)
	runtime.UnlockOSThread()
}

func (player *Player) Auth(username, password string, isMd5 bool) {
	handle, tid := player.acquireHandle()
	if handle == nil {
		return
	}
	defer player.releaseHandle(tid)

	cusername := C.CString(username)
	defer C.free(unsafe.Pointer(cusername))
	cpassword := C.CString(password)
	defer C.free(unsafe.Pointer(cpassword))

	C.crp_auth(handle, cusername, cpassword, C.bool(isMd5))
}

func (player *Player) Play(url string, option Option, callback Callback) {
	handle, tid := player.acquireHandle()
	if handle == nil {
		return
	}
	defer player.releaseHandle(tid)

	C.crp_stop(handle)

	var coption C.struct_Option
	coption.transport = C.int(option.Transport)
	coption.video.width = C.int(option.Width)
	coption.video.height = C.int(option.Height)
	coption.video.format = C.int(option.VideoFormat)
	hwLen := len(option.HWDevice)
	if hwLen >= len(coption.video.hw_device) {
		hwLen = len(coption.video.hw_device) - 1
	}
	for i := 0; i < hwLen; i++ {
		coption.video.hw_device[i] = C.char(option.HWDevice[i])
	}
	coption.enable_audio = C.bool(option.EnableAudio)
	coption.audio.sample_rate = C.int(option.SampleRate)
	coption.audio.channels = C.int(option.Channels)
	coption.audio.format = C.int(option.AudioFormat)
	coption.timeout = C.int64_t(option.Timeout)

	curl := C.CString(url)
	defer C.free(unsafe.Pointer(curl))

	var userData C.uintptr_t
	player.mu.Lock()
	if player.destroyed || player.handle != handle {
		player.mu.Unlock()
		return
	}
	if player.cbBox == nil {
		player.cbBox = &callbackBox{}
	}
	player.cbBox.set(callback)
	if callback != nil {
		if !player.hasCb {
			player.cbHandle = cgo.NewHandle(player.cbBox)
			player.hasCb = true
		}
		userData = C.uintptr_t(player.cbHandle)
	}
	player.mu.Unlock()

	C.crp_play_go(handle, curl, &coption, userData)
}

func (player *Player) Replay() {
	handle, tid := player.acquireHandle()
	if handle == nil {
		return
	}
	defer player.releaseHandle(tid)
	C.crp_replay(handle)
}

func (player *Player) Stop() {
	handle, tid := player.acquireHandle()
	if handle == nil {
		return
	}
	defer player.releaseHandle(tid)
	C.crp_stop(handle)
}

func VersionCode() int {
	return int(C.crp_version_code())
}

func VersionStr() string {
	return C.GoString(C.crp_version_str())
}
