#include <algorithm>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <unordered_map>
#include <jni.h>
#if defined(ANDROID) || defined(__ANDROID__)
#include <android/native_window.h>
#include <android/native_window_jni.h>
#endif
#include "coralreefplayer.h"

#if defined(ANDROID) || defined(__ANDROID__)
#define JENV_TYPE JNIEnv
#else
#define JENV_TYPE void
#endif

static std::mutex g_mutex;
JavaVM *g_jvm = NULL;
jclass g_frame_class = NULL;
std::unordered_map<crp_handle, jobject> g_callbacks;

static void ThrowJavaException(JNIEnv* jenv, const char* exc, const char* msg) {
    jenv->ExceptionClear();
    jclass cls = jenv->FindClass(exc);
    if (cls) {
        jenv->ThrowNew(cls, msg);
        jenv->DeleteLocalRef(cls);
    }
}

static bool ClearIfException(JNIEnv *jenv) {
    if (jenv->ExceptionCheck()) {
        jenv->ExceptionDescribe();
        jenv->ExceptionClear();
        return true;
    }
    return false;
}

void java_callback(int event, void *data, void *user_data) {
    JavaVM *jvm = NULL;
    jclass frame_cls = NULL;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        jvm = g_jvm;
        frame_cls = g_frame_class;
    }
    if (jvm == NULL) {
        return;
    }

    JNIEnv *jenv = NULL;
    jint result = jvm->GetEnv((void **) &jenv, JNI_VERSION_1_6);
    bool attached = false;
    if (result == JNI_EDETACHED) {
        if (jvm->AttachCurrentThread((JENV_TYPE **) &jenv, NULL) != JNI_OK || jenv == NULL) {
            return;
        }
        attached = true;
    } else if (result != JNI_OK || jenv == NULL) {
        return;
    }

    if (jenv->PushLocalFrame(32) != 0) {
        jenv->ExceptionClear();
        if (attached) {
            jvm->DetachCurrentThread();
        }
        return;
    }

    jobject callback = NULL;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_callbacks.find((crp_handle) user_data);
        if (it != g_callbacks.end() && it->second != NULL) {
            callback = jenv->NewLocalRef(it->second);
        }
    }

    if (callback != NULL) {
        jclass cls = jenv->GetObjectClass(callback);
        if (!ClearIfException(jenv) && cls != NULL) {
            if (event == CRP_EV_NEW_FRAME) {
                if (data != NULL && frame_cls != NULL) {
                    Frame *frame = (Frame *) data;
                    jmethodID method = jenv->GetMethodID(cls, "onFrame", "(ZLcn/oureda/coralreefplayer/Frame;)V");
                    jmethodID ctor = (!ClearIfException(jenv) && method)
                        ? jenv->GetMethodID(frame_cls, "<init>", "()V") : NULL;
                    jclass bb_cls = (!ClearIfException(jenv) && ctor)
                        ? jenv->FindClass("java/nio/ByteBuffer") : NULL;
                    if (!ClearIfException(jenv) && method && ctor && bb_cls) {
                        jobject jframe = jenv->NewObject(frame_cls, ctor);
                        if (!ClearIfException(jenv) && jframe) {
                            jfieldID f_width = jenv->GetFieldID(frame_cls, "width", "I");
                            jfieldID f_height = (!ClearIfException(jenv) && f_width)
                                ? jenv->GetFieldID(frame_cls, "height", "I") : NULL;
                            jfieldID f_format = (!ClearIfException(jenv) && f_height)
                                ? jenv->GetFieldID(frame_cls, "format", "I") : NULL;
                            jfieldID f_data = (!ClearIfException(jenv) && f_format)
                                ? jenv->GetFieldID(frame_cls, "data", "[Ljava/nio/ByteBuffer;") : NULL;
                            jfieldID f_stride = (!ClearIfException(jenv) && f_data)
                                ? jenv->GetFieldID(frame_cls, "stride", "[I") : NULL;
                            jfieldID f_pts = (!ClearIfException(jenv) && f_stride)
                                ? jenv->GetFieldID(frame_cls, "pts", "J") : NULL;
                            if (!ClearIfException(jenv) && f_pts) {
                                jenv->SetIntField(jframe, f_width, frame->width);
                                jenv->SetIntField(jframe, f_height, frame->height);
                                jenv->SetIntField(jframe, f_format, frame->format);
                                jobjectArray jdata = jenv->NewObjectArray(4, bb_cls, NULL);
                                if (!ClearIfException(jenv) && jdata) {
                                    bool ok = true;
                                    for (int i = 0; i < 4; i++) {
                                        if (frame->data[i] == NULL) {
                                            break;
                                        }
                                        int plane_h = frame->height >> !!i;
                                        jlong plane_len = (frame->stride[i] > 0 && plane_h > 0)
                                            ? static_cast<jlong>(frame->stride[i]) * static_cast<jlong>(plane_h)
                                            : 0;
                                        if (plane_len > 0) {
                                            jobject buffer = jenv->NewDirectByteBuffer(frame->data[i], plane_len);
                                            if (ClearIfException(jenv)) {
                                                ok = false;
                                                break;
                                            }
                                            if (buffer) {
                                                jenv->SetObjectArrayElement(jdata, i, buffer);
                                                if (ClearIfException(jenv)) {
                                                    ok = false;
                                                    break;
                                                }
                                            }
                                        }
                                    }
                                    if (ok) {
                                        jenv->SetObjectField(jframe, f_data, jdata);
                                    }
                                }
                                jintArray stride = jenv->NewIntArray(4);
                                if (!ClearIfException(jenv) && stride) {
                                    jenv->SetIntArrayRegion(stride, 0, 4, (const jint*) frame->stride);
                                    if (!ClearIfException(jenv)) {
                                        jenv->SetObjectField(jframe, f_stride, stride);
                                    }
                                }
                                jenv->SetLongField(jframe, f_pts, (jlong) frame->pts);
                                jenv->CallVoidMethod(callback, method, JNI_FALSE, jframe);
                            }
                        }
                    }
                }
            } else if (event == CRP_EV_NEW_AUDIO) {
                if (data != NULL && frame_cls != NULL) {
                    Frame *frame = (Frame *) data;
                    jmethodID method = jenv->GetMethodID(cls, "onFrame", "(ZLcn/oureda/coralreefplayer/Frame;)V");
                    jmethodID ctor = (!ClearIfException(jenv) && method)
                        ? jenv->GetMethodID(frame_cls, "<init>", "()V") : NULL;
                    jclass bb_cls = (!ClearIfException(jenv) && ctor)
                        ? jenv->FindClass("java/nio/ByteBuffer") : NULL;
                    if (!ClearIfException(jenv) && method && ctor && bb_cls) {
                        jobject jframe = jenv->NewObject(frame_cls, ctor);
                        if (!ClearIfException(jenv) && jframe) {
                            jfieldID f_sampleRate = jenv->GetFieldID(frame_cls, "sampleRate", "I");
                            jfieldID f_channels = (!ClearIfException(jenv) && f_sampleRate)
                                ? jenv->GetFieldID(frame_cls, "channels", "I") : NULL;
                            jfieldID f_format = (!ClearIfException(jenv) && f_channels)
                                ? jenv->GetFieldID(frame_cls, "format", "I") : NULL;
                            jfieldID f_data = (!ClearIfException(jenv) && f_format)
                                ? jenv->GetFieldID(frame_cls, "data", "[Ljava/nio/ByteBuffer;") : NULL;
                            jfieldID f_stride = (!ClearIfException(jenv) && f_data)
                                ? jenv->GetFieldID(frame_cls, "stride", "[I") : NULL;
                            jfieldID f_pts = (!ClearIfException(jenv) && f_stride)
                                ? jenv->GetFieldID(frame_cls, "pts", "J") : NULL;
                            if (!ClearIfException(jenv) && f_pts) {
                                jenv->SetIntField(jframe, f_sampleRate, frame->sample_rate);
                                jenv->SetIntField(jframe, f_channels, frame->channels);
                                jenv->SetIntField(jframe, f_format, frame->format);
                                jobjectArray jdata = jenv->NewObjectArray(1, bb_cls, NULL);
                                if (!ClearIfException(jenv) && jdata) {
                                    bool ok = true;
                                    if (frame->data[0] != NULL && frame->stride[0] > 0) {
                                        jobject buffer = jenv->NewDirectByteBuffer(frame->data[0], frame->stride[0]);
                                        if (ClearIfException(jenv)) {
                                            ok = false;
                                        } else if (buffer) {
                                            jenv->SetObjectArrayElement(jdata, 0, buffer);
                                            if (ClearIfException(jenv)) {
                                                ok = false;
                                            }
                                        }
                                    }
                                    if (ok) {
                                        jenv->SetObjectField(jframe, f_data, jdata);
                                    }
                                }
                                jintArray stride = jenv->NewIntArray(1);
                                if (!ClearIfException(jenv) && stride) {
                                    jenv->SetIntArrayRegion(stride, 0, 1, (const jint*) frame->stride);
                                    if (!ClearIfException(jenv)) {
                                        jenv->SetObjectField(jframe, f_stride, stride);
                                    }
                                }
                                jenv->SetLongField(jframe, f_pts, (jlong) frame->pts);
                                jenv->CallVoidMethod(callback, method, JNI_TRUE, jframe);
                            }
                        }
                    }
                }
            } else if (event == CRP_EV_VIDEO_EXTRADATA || event == CRP_EV_AUDIO_EXTRADATA) {
                jmethodID method = jenv->GetMethodID(cls, "onEvent", "(ILjava/lang/Object;)V");
                if (!ClearIfException(jenv) && method && data != NULL) {
                    EventData *ed = (EventData *) data;
                    jsize len = (ed->extra_data.data != NULL && ed->extra_data.size > 0)
                        ? static_cast<jsize>(ed->extra_data.size) : 0;
                    jbyteArray jbytes = jenv->NewByteArray(len);
                    if (!ClearIfException(jenv) && jbytes) {
                        bool ok = true;
                        if (len > 0) {
                            jenv->SetByteArrayRegion(jbytes, 0, len, (const jbyte*) ed->extra_data.data);
                            if (ClearIfException(jenv)) {
                                ok = false;
                            }
                        }
                        if (ok) {
                            jenv->CallVoidMethod(callback, method, event, jbytes);
                        }
                    }
                }
            } else {
                jmethodID method = jenv->GetMethodID(cls, "onEvent", "(ILjava/lang/Object;)V");
                jclass long_cls = (!ClearIfException(jenv) && method)
                    ? jenv->FindClass("java/lang/Long") : NULL;
                jmethodID long_ctor = (!ClearIfException(jenv) && long_cls)
                    ? jenv->GetMethodID(long_cls, "<init>", "(J)V") : NULL;
                if (!ClearIfException(jenv) && method && long_cls && long_ctor) {
                    jobject jdata = jenv->NewObject(long_cls, long_ctor, (jlong) (intptr_t) data);
                    if (!ClearIfException(jenv) && jdata) {
                        jenv->CallVoidMethod(callback, method, event, jdata);
                    }
                }
            }
        }
        ClearIfException(jenv);
    }

    jenv->PopLocalFrame(NULL);
    if (attached) {
        jvm->DetachCurrentThread();
    }
}

jlong create(JNIEnv *jenv, jclass jcls) {
    (void) jenv;
    (void) jcls;
    return (jlong) (intptr_t) crp_create();
}

void destroy(JNIEnv *jenv, jclass jcls, jlong jarg1) {
    (void) jcls;
    crp_handle handle = (crp_handle) (intptr_t) jarg1;
    if (handle == NULL) {
        return;
    }
    crp_destroy(handle);
    jobject old_cb = NULL;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_callbacks.find(handle);
        if (it != g_callbacks.end()) {
            old_cb = it->second;
            g_callbacks.erase(it);
        }
    }
    if (old_cb != NULL) {
        jenv->DeleteGlobalRef(old_cb);
    }
}

void auth(JNIEnv *jenv, jclass jcls, jlong jarg1, jstring jarg2, jstring jarg3, jboolean jarg4) {
    (void) jcls;
    crp_handle arg1 = (crp_handle) (intptr_t) jarg1;
    if (arg1 == NULL) {
        return;
    }
    if (jarg2 == NULL || jarg3 == NULL) {
        ThrowJavaException(jenv, "java/lang/NullPointerException", "username and password must not be null");
        return;
    }
    const char *arg2 = jenv->GetStringUTFChars(jarg2, 0);
    if (arg2 == NULL) {
        return;
    }
    const char *arg3 = jenv->GetStringUTFChars(jarg3, 0);
    if (arg3 == NULL) {
        jenv->ReleaseStringUTFChars(jarg2, arg2);
        return;
    }
    bool arg4 = jarg4 ? true : false;

    crp_auth(arg1, arg2, arg3, arg4);

    jenv->ReleaseStringUTFChars(jarg2, arg2);
    jenv->ReleaseStringUTFChars(jarg3, arg3);
}

void play(JNIEnv *jenv, jclass jcls, jlong jarg1, jstring jarg2, jobject jarg3, jobject jarg4) {
    (void) jcls;
    crp_handle arg1 = (crp_handle) (intptr_t) jarg1;
    if (arg1 == NULL) {
        return;
    }
    if (jarg2 == NULL) {
        ThrowJavaException(jenv, "java/lang/NullPointerException", "url must not be null");
        return;
    }
    const char *arg2 = jenv->GetStringUTFChars(jarg2, 0);
    if (arg2 == NULL) {
        return;
    }

    Option option{};
    if (jarg3 != NULL) {
        jclass cls = jenv->GetObjectClass(jarg3);
        if (cls != NULL) {
            jfieldID f_transport = jenv->GetFieldID(cls, "transport", "I");
            jfieldID f_width = (!jenv->ExceptionCheck() && f_transport) ? jenv->GetFieldID(cls, "width", "I") : NULL;
            jfieldID f_height = (!jenv->ExceptionCheck() && f_width) ? jenv->GetFieldID(cls, "height", "I") : NULL;
            jfieldID f_videoFormat = (!jenv->ExceptionCheck() && f_height) ? jenv->GetFieldID(cls, "videoFormat", "I") : NULL;
            jfieldID f_hwDevice = (!jenv->ExceptionCheck() && f_videoFormat) ? jenv->GetFieldID(cls, "hwDevice", "Ljava/lang/String;") : NULL;
            jfieldID f_enableAudio = (!jenv->ExceptionCheck() && f_hwDevice) ? jenv->GetFieldID(cls, "enableAudio", "Z") : NULL;
            jfieldID f_sampleRate = (!jenv->ExceptionCheck() && f_enableAudio) ? jenv->GetFieldID(cls, "sampleRate", "I") : NULL;
            jfieldID f_channels = (!jenv->ExceptionCheck() && f_sampleRate) ? jenv->GetFieldID(cls, "channels", "I") : NULL;
            jfieldID f_audioFormat = (!jenv->ExceptionCheck() && f_channels) ? jenv->GetFieldID(cls, "audioFormat", "I") : NULL;
            jfieldID f_timeout = (!jenv->ExceptionCheck() && f_audioFormat) ? jenv->GetFieldID(cls, "timeout", "J") : NULL;
            if (!jenv->ExceptionCheck() && f_timeout) {
                option.transport = jenv->GetIntField(jarg3, f_transport);
                option.video.width = jenv->GetIntField(jarg3, f_width);
                option.video.height = jenv->GetIntField(jarg3, f_height);
                option.video.format = jenv->GetIntField(jarg3, f_videoFormat);
                jstring str = (jstring) jenv->GetObjectField(jarg3, f_hwDevice);
                if (str != NULL) {
                    const char* hwDevice = jenv->GetStringUTFChars(str, NULL);
                    if (hwDevice != NULL) {
                        strncpy(option.video.hw_device, hwDevice, sizeof(option.video.hw_device) - 1);
                        option.video.hw_device[sizeof(option.video.hw_device) - 1] = '\0';
                        jenv->ReleaseStringUTFChars(str, hwDevice);
                    }
                    jenv->DeleteLocalRef(str);
                    if (jenv->ExceptionCheck()) {
                        jenv->DeleteLocalRef(cls);
                        jenv->ReleaseStringUTFChars(jarg2, arg2);
                        return;
                    }
                }
                option.enable_audio = jenv->GetBooleanField(jarg3, f_enableAudio);
                option.audio.sample_rate = jenv->GetIntField(jarg3, f_sampleRate);
                option.audio.channels = jenv->GetIntField(jarg3, f_channels);
                option.audio.format = jenv->GetIntField(jarg3, f_audioFormat);
                option.timeout = jenv->GetLongField(jarg3, f_timeout);
            }
            jenv->DeleteLocalRef(cls);
            if (jenv->ExceptionCheck()) {
                jenv->ReleaseStringUTFChars(jarg2, arg2);
                return;
            }
        }
    }

    // Stop any previous stream before deleting/replacing the GlobalRef.
    crp_stop(arg1);

    jobject new_cb = (jarg4 != NULL) ? jenv->NewGlobalRef(jarg4) : NULL;
    jobject old_cb = NULL;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_callbacks.find(arg1);
        if (it != g_callbacks.end()) {
            old_cb = it->second;
            if (new_cb != NULL) {
                it->second = new_cb;
            } else {
                g_callbacks.erase(it);
            }
        } else if (new_cb != NULL) {
            g_callbacks.emplace(arg1, new_cb);
        }
    }
    if (old_cb != NULL) {
        jenv->DeleteGlobalRef(old_cb);
    }

    crp_play(arg1, arg2, &option, new_cb != NULL ? java_callback : NULL, arg1);

    jenv->ReleaseStringUTFChars(jarg2, arg2);
}

void replay(JNIEnv *jenv, jclass jcls, jlong jarg1) {
    (void) jenv;
    (void) jcls;
    crp_handle handle = (crp_handle) (intptr_t) jarg1;
    if (handle == NULL) {
        return;
    }
    crp_replay(handle);
}

void stop(JNIEnv *jenv, jclass jcls, jlong jarg1) {
    (void) jenv;
    (void) jcls;
    crp_handle handle = (crp_handle) (intptr_t) jarg1;
    if (handle == NULL) {
        return;
    }
    crp_stop(handle);
}

jint version_code(JNIEnv *jenv, jclass jcls) {
    (void) jenv;
    (void) jcls;
    return (jint) crp_version_code();
}

jstring version_str(JNIEnv *jenv, jclass jcls) {
    (void) jcls;
    return jenv->NewStringUTF(crp_version_str());
}

#if defined(ANDROID) || defined(__ANDROID__)
void render(JNIEnv *env, jclass cls, jobject surface, jobject frame) {
    (void) cls;
    if (surface == NULL || frame == NULL || g_frame_class == NULL) {
        return;
    }
    jclass cls2 = g_frame_class;
    int width = env->GetIntField(frame, env->GetFieldID(cls2, "width", "I"));
    int height = env->GetIntField(frame, env->GetFieldID(cls2, "height", "I"));
    if (width <= 0 || height <= 0) {
        return;
    }
    jobjectArray data = static_cast<jobjectArray>(env->GetObjectField(
            frame, env->GetFieldID(cls2, "data", "[Ljava/nio/ByteBuffer;")));
    if (data == NULL || env->GetArrayLength(data) < 1) {
        if (data != NULL) env->DeleteLocalRef(data);
        return;
    }
    jobject buffer = env->GetObjectArrayElement(data, 0);
    env->DeleteLocalRef(data);
    if (buffer == NULL) {
        return;
    }
    uint8_t *pData = static_cast<uint8_t *>(env->GetDirectBufferAddress(buffer));
    jlong capacity = env->GetDirectBufferCapacity(buffer);
    if (pData == NULL || capacity <= 0) {
        env->DeleteLocalRef(buffer);
        return;
    }

    jintArray stride = static_cast<jintArray>(env->GetObjectField(
            frame, env->GetFieldID(cls2, "stride", "[I")));
    if (stride == NULL || env->GetArrayLength(stride) < 1) {
        if (stride != NULL) env->DeleteLocalRef(stride);
        env->DeleteLocalRef(buffer);
        return;
    }
    jint *pStride = env->GetIntArrayElements(stride, NULL);
    if (pStride == NULL) {
        env->DeleteLocalRef(stride);
        env->DeleteLocalRef(buffer);
        return;
    }
    int srcLineSize = pStride[0];
    env->ReleaseIntArrayElements(stride, pStride, JNI_ABORT);
    env->DeleteLocalRef(stride);

    if (srcLineSize <= 0 || static_cast<jlong>(srcLineSize) * static_cast<jlong>(height) > capacity) {
        env->DeleteLocalRef(buffer);
        return;
    }

    ANativeWindow *nativeWindow = ANativeWindow_fromSurface(env, surface);
    if (nativeWindow == NULL) {
        env->DeleteLocalRef(buffer);
        return;
    }

    if (ANativeWindow_setBuffersGeometry(nativeWindow, width, height, WINDOW_FORMAT_RGBA_8888) == 0) {
        ANativeWindow_Buffer nativeWindowBuffer{};
        if (ANativeWindow_lock(nativeWindow, &nativeWindowBuffer, nullptr) == 0) {
            uint8_t *dstBuffer = static_cast<uint8_t *>(nativeWindowBuffer.bits);
            int dstLineSize = nativeWindowBuffer.stride * 4;
            int rows = std::min(height, nativeWindowBuffer.height);
            int copyBytes = std::min(srcLineSize, dstLineSize);
            if (dstBuffer != NULL && rows > 0 && copyBytes > 0) {
                for (int i = 0; i < rows; ++i) {
                    memcpy(dstBuffer + static_cast<size_t>(i) * static_cast<size_t>(dstLineSize),
                           pData + static_cast<size_t>(i) * static_cast<size_t>(srcLineSize),
                           static_cast<size_t>(copyBytes));
                }
            }
            ANativeWindow_unlockAndPost(nativeWindow);
        }
    }

    ANativeWindow_release(nativeWindow);
    env->DeleteLocalRef(buffer);
}
#endif

static int registerNativeMethods(JNIEnv *env, const char *className, std::initializer_list<JNINativeMethod> methods) {
    jclass cls = env->FindClass(className);
    if (cls == NULL) {
        return JNI_ERR;
    }
    int rc = env->RegisterNatives(cls, methods.begin(), static_cast<jint>(methods.size()));
    env->DeleteLocalRef(cls);
    return rc < 0 ? JNI_ERR : JNI_OK;
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *jvm, void *reserved) {
    (void) reserved;
    JNIEnv *jenv = NULL;
    if (jvm->GetEnv((void **)&jenv, JNI_VERSION_1_6) != JNI_OK) {
        return JNI_ERR;
    }

    if (registerNativeMethods(jenv, "cn/oureda/coralreefplayer/NativeMethods", {
        {const_cast<char*>("crp_create"), const_cast<char*>("()J"), (void *)create},
        {const_cast<char*>("crp_destroy"), const_cast<char*>("(J)V"), (void *)destroy},
        {const_cast<char*>("crp_auth"), const_cast<char*>("(JLjava/lang/String;Ljava/lang/String;Z)V"), (void *)auth},
        {const_cast<char*>("crp_play"), const_cast<char*>("(JLjava/lang/String;Ljava/lang/Object;Ljava/lang/Object;)V"), (void *)play},
        {const_cast<char*>("crp_replay"), const_cast<char*>("(J)V"), (void *)replay},
        {const_cast<char*>("crp_stop"), const_cast<char*>("(J)V"), (void *)stop},
        {const_cast<char*>("crp_version_code"), const_cast<char*>("()I"), (void *)version_code},
        {const_cast<char*>("crp_version_str"), const_cast<char*>("()Ljava/lang/String;"), (void *)version_str},
    }) != JNI_OK) {
        return JNI_ERR;
    }

#if defined(ANDROID) || defined(__ANDROID__)
    if (registerNativeMethods(jenv, "cn/oureda/coralreefplayer/PlayerView", {
        {const_cast<char*>("renderYUVOnSurface"), const_cast<char*>("(Landroid/view/Surface;Lcn/oureda/coralreefplayer/Frame;)V"), (void *)render},
    }) != JNI_OK) {
        return JNI_ERR;
    }
#endif

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_jvm = jvm;
        // See https://developer.android.google.cn/training/articles/perf-jni?hl=zh-cn#faq:-why-didnt-findclass-find-my-class
        jclass cls = jenv->FindClass("cn/oureda/coralreefplayer/Frame");
        if (cls == NULL) {
            return JNI_ERR;
        }
        g_frame_class = (jclass) jenv->NewGlobalRef(cls);
        jenv->DeleteLocalRef(cls);
    }

    return JNI_VERSION_1_6;
}
