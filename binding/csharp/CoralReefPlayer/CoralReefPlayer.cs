using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;
using System.Threading;
using static CoralReefPlayer.NativeMethods;

namespace CoralReefPlayer
{
    public enum Transport
    {
        UDP = 0,
        TCP = 1,
    }

    public enum Format
    {
        YUV420P = 0,
        NV12 = 1,
        NV21 = 2,
        RGB24 = 3,
        BGR24 = 4,
        ARGB32 = 5,
        RGBA32 = 6,
        ABGR32 = 7,
        BGRA32 = 8,

        U8 = 0,
        S16 = 1,
        S32 = 2,
        F32 = 3,
    }

    public enum Event
    {
        NEW_FRAME = 0,
        ERROR = 1,
        START = 2,
        PLAYING = 3,
        END = 4,
        STOP = 5,
        NEW_AUDIO = 6,
        VIDEO_EXTRADATA = 7,
        AUDIO_EXTRADATA = 8,
    }

    public struct Option
    {
        public Transport Transport;
        public int Width;
        public int Height;
        public Format VideoFormat;
        public string HWDevice;
        public bool EnableAudio;
        public int SampleRate;
        public int Channels;
        public Format AudioFormat;
        public long Timeout;
    }

    public struct Frame
    {
        public int Width;
        public int Height;
        public int SampleRate;
        public int Channels;
        public Format Format;
        public UnmanagedMemoryStream[] Data;
        public int[] Stride;
        public ulong PTS;
    }

    public interface ICallback
    {
        void OnEvent(Event ev, object data);
        void OnFrame(bool isAudio, Frame frame);
    }

    public class ActionCallback : ICallback
    {
        private Action<Event, object> EventListener;
        private Action<bool, Frame> FrameListener;

        public ActionCallback(Action<Event, object> eventListener, Action<bool, Frame> frameListener)
        {
            EventListener = eventListener;
            FrameListener = frameListener;
        }

        public void OnEvent(Event ev, object data)
        {
            EventListener?.Invoke(ev, data);
        }

        public void OnFrame(bool isAudio, Frame frame)
        {
            FrameListener?.Invoke(isAudio, frame);
        }
    }

    public class Player : IDisposable
    {
        // Decoupled callback holder with no reference to Player so GCHandle pinning
        // NativeDelegate never keeps an abandoned Player alive past finalization.
        private sealed class CallbackBox
        {
            [ThreadStatic]
            private static CallbackBox executingBox;

            public static CallbackBox ExecutingBox => executingBox;

            public volatile ICallback Current;
            public readonly crp_callback NativeDelegate;

            public CallbackBox()
            {
                NativeDelegate = Invoke;
            }

            private void Invoke(int ev, IntPtr data, IntPtr userData)
            {
                ICallback callback = Current;
                if (callback == null)
                    return;

                CallbackBox prev = executingBox;
                executingBox = this;
                try
                {
                    Event ev2 = (Event)ev;
                    if (ev2 == Event.NEW_FRAME)
                    {
                        if (data == IntPtr.Zero)
                            return;
                        CFrame cFrame = Marshal.PtrToStructure<CFrame>(data);
                        Frame frame = new Frame
                        {
                            Width = cFrame.width,
                            Height = cFrame.height,
                            Format = (Format)cFrame.format,
                            Data = new UnmanagedMemoryStream[4],
                            Stride = new int[4],
                            PTS = cFrame.pts,
                        };
                        unsafe
                        {
                            for (int i = 0; i < 4; i++)
                            {
                                byte* pData = (byte*)cFrame.data[i].ToPointer();
                                int planeHeight = i > 0 ? cFrame.height / 2 : cFrame.height;
                                long length = (cFrame.stride[i] > 0 && planeHeight > 0)
                                    ? (long)cFrame.stride[i] * planeHeight : 0;
                                if (pData != null && length > 0)
                                    frame.Data[i] = new UnmanagedMemoryStream(pData, length);
                                frame.Stride[i] = cFrame.stride[i];
                            }
                        }
                        callback.OnFrame(false, frame);
                    }
                    else if (ev2 == Event.NEW_AUDIO)
                    {
                        if (data == IntPtr.Zero)
                            return;
                        CFrame cFrame = Marshal.PtrToStructure<CFrame>(data);
                        Frame frame = new Frame
                        {
                            SampleRate = cFrame.width,
                            Channels = cFrame.height,
                            Format = (Format)cFrame.format,
                            Data = new UnmanagedMemoryStream[1],
                            Stride = new int[1],
                            PTS = cFrame.pts,
                        };
                        unsafe
                        {
                            byte* pData = (byte*)cFrame.data[0].ToPointer();
                            int length = cFrame.stride[0];
                            if (pData != null && length > 0)
                                frame.Data[0] = new UnmanagedMemoryStream(pData, length);
                            frame.Stride[0] = cFrame.stride[0];
                        }
                        callback.OnFrame(true, frame);
                    }
                    else if (ev2 == Event.VIDEO_EXTRADATA || ev2 == Event.AUDIO_EXTRADATA)
                    {
                        if (data == IntPtr.Zero)
                            return;
                        CExtraData cExtraData = Marshal.PtrToStructure<CExtraData>(data);
                        int size = (cExtraData.data != IntPtr.Zero && cExtraData.size > 0) ? cExtraData.size : 0;
                        byte[] extraData = new byte[size];
                        if (size > 0)
                        {
                            Marshal.Copy(cExtraData.data, extraData, 0, size);
                        }
                        callback.OnEvent(ev2, extraData);
                    }
                    else
                    {
                        callback.OnEvent(ev2, data.ToInt64());
                    }
                }
                finally
                {
                    executingBox = prev;
                }
            }
        }

        private readonly object syncLock = new object();
        private readonly List<int> activeThreads = new List<int>();
        private IntPtr handle;
        private CallbackBox callbackBox;
        private GCHandle callbackHandle;
        private bool disposed;
        private bool handleClaimed;
        private bool destroyDone;
        private int destroyThreadId;

        public Player()
        {
            handle = crp_create();
        }

        ~Player()
        {
            Dispose(false);
        }

        public void Dispose()
        {
            Dispose(true);
            GC.SuppressFinalize(this);
        }

        protected virtual void Dispose(bool disposing)
        {
            ReleaseInternal();
        }

        public void Release()
        {
            ReleaseInternal();
            GC.SuppressFinalize(this);
        }

        private void ClaimDestroyLocked(int tid, out IntPtr h, out CallbackBox box, out GCHandle oldHandle, out bool hasOldHandle)
        {
            handleClaimed = true;
            destroyThreadId = tid;
            h = handle;
            handle = IntPtr.Zero;
            box = callbackBox;
            if (callbackHandle.IsAllocated)
            {
                oldHandle = callbackHandle;
                callbackHandle = default;
                hasOldHandle = true;
            }
            else
            {
                oldHandle = default;
                hasOldHandle = false;
            }
        }

        private void RunDestroy(IntPtr h, CallbackBox box, GCHandle oldHandle, bool hasOldHandle)
        {
            try
            {
                if (h != IntPtr.Zero)
                {
                    crp_destroy(h);
                }
                if (box != null)
                {
                    box.Current = null;
                }
                if (hasOldHandle)
                {
                    oldHandle.Free();
                }
            }
            finally
            {
                lock (syncLock)
                {
                    callbackBox = null;
                    destroyDone = true;
                    Monitor.PulseAll(syncLock);
                }
            }
        }

        private bool TryAcquireHandle(out IntPtr h)
        {
            lock (syncLock)
            {
                if (disposed || handle == IntPtr.Zero)
                {
                    h = IntPtr.Zero;
                    return false;
                }
                h = handle;
                activeThreads.Add(Thread.CurrentThread.ManagedThreadId);
                return true;
            }
        }

        private void ReleaseHandleCall()
        {
            IntPtr h = IntPtr.Zero;
            CallbackBox box = null;
            GCHandle oldHandle = default;
            bool hasOldHandle = false;
            bool shouldDestroy = false;
            int tid = Thread.CurrentThread.ManagedThreadId;
            lock (syncLock)
            {
                int idx = activeThreads.LastIndexOf(tid);
                if (idx >= 0)
                {
                    activeThreads.RemoveAt(idx);
                }
                if (activeThreads.Count == 0 && disposed)
                {
                    if (!handleClaimed)
                    {
                        ClaimDestroyLocked(tid, out h, out box, out oldHandle, out hasOldHandle);
                        shouldDestroy = true;
                    }
                    Monitor.PulseAll(syncLock);
                }
            }
            if (shouldDestroy)
            {
                RunDestroy(h, box, oldHandle, hasOldHandle);
            }
        }

        private void ReleaseInternal()
        {
            IntPtr h = IntPtr.Zero;
            CallbackBox box = null;
            GCHandle oldHandle = default;
            bool hasOldHandle = false;
            bool shouldDestroy = false;
            int tid = Thread.CurrentThread.ManagedThreadId;
            lock (syncLock)
            {
                disposed = true;
                bool inActiveCall = activeThreads.Contains(tid);
                bool inCallback = callbackBox != null &&
                    ReferenceEquals(CallbackBox.ExecutingBox, callbackBox);
                if (inActiveCall || (inCallback && activeThreads.Count > 0))
                {
                    // Re-entrant Release() from an active native call (e.g. EVENT_STOP) or a
                    // callback racing with Stop()/Play(): suppress further callbacks and defer
                    // crp_destroy until activeThreads drains to 0 in ReleaseHandleCall().
                    if (callbackBox != null)
                    {
                        callbackBox.Current = null;
                    }
                    return;
                }
                if (handleClaimed)
                {
                    if (destroyDone || destroyThreadId == tid || inCallback)
                    {
                        return;
                    }
                    while (!destroyDone)
                    {
                        Monitor.Wait(syncLock);
                    }
                    return;
                }
                while (activeThreads.Count > 0)
                {
                    Monitor.Wait(syncLock);
                }
                if (!handleClaimed)
                {
                    ClaimDestroyLocked(tid, out h, out box, out oldHandle, out hasOldHandle);
                    shouldDestroy = true;
                }
                else
                {
                    while (!destroyDone)
                    {
                        Monitor.Wait(syncLock);
                    }
                    return;
                }
            }
            if (shouldDestroy)
            {
                RunDestroy(h, box, oldHandle, hasOldHandle);
            }
        }

        public void Auth(string username, string password, bool isMD5)
        {
            if (!TryAcquireHandle(out IntPtr h))
                return;
            try
            {
                crp_auth(h, username, password, isMD5);
            }
            finally
            {
                ReleaseHandleCall();
            }
        }

        public void Play(string url, Option option, ICallback callback)
        {
            if (url == null)
                throw new ArgumentNullException(nameof(url));
            if (!TryAcquireHandle(out IntPtr h))
                return;
            try
            {
                crp_stop(h);

                COption cOption = new COption
                {
                    transport = (int)option.Transport,
                    video_width = option.Width,
                    video_height = option.Height,
                    video_format = (int)option.VideoFormat,
                    hw_device = option.HWDevice ?? string.Empty,
                    enable_audio = option.EnableAudio,
                    audio_sample_rate = option.SampleRate,
                    audio_channels = option.Channels,
                    audio_format = (int)option.AudioFormat,
                    timeout = option.Timeout,
                };

                crp_callback cbToPass = null;
                lock (syncLock)
                {
                    if (disposed || handle != h)
                        return;
                    if (callback != null)
                    {
                        if (callbackBox == null)
                        {
                            callbackBox = new CallbackBox();
                            callbackHandle = GCHandle.Alloc(callbackBox.NativeDelegate);
                        }
                        callbackBox.Current = callback;
                        cbToPass = callbackBox.NativeDelegate;
                    }
                    else if (callbackBox != null)
                    {
                        callbackBox.Current = null;
                    }
                }

                crp_play(h, url, ref cOption, cbToPass, IntPtr.Zero);
            }
            finally
            {
                ReleaseHandleCall();
            }
        }

        public void Replay()
        {
            if (!TryAcquireHandle(out IntPtr h))
                return;
            try
            {
                crp_replay(h);
            }
            finally
            {
                ReleaseHandleCall();
            }
        }

        public void Stop()
        {
            if (!TryAcquireHandle(out IntPtr h))
                return;
            try
            {
                crp_stop(h);
            }
            finally
            {
                ReleaseHandleCall();
            }
        }

        public static int VersionCode()
        {
            return crp_version_code();
        }

        public static string VersionStr()
        {
            IntPtr pStr = crp_version_str();
            return Marshal.PtrToStringAnsi(pStr);
        }
    }
}
