#include <pybind11/pybind11.h>
#include <pybind11/functional.h>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>
#include "coralreefplayer.h"

namespace py = pybind11;

namespace {

struct OwnedBuffer {
    std::vector<uint8_t> data;
    std::vector<py::ssize_t> shape;
    std::vector<py::ssize_t> strides;

    OwnedBuffer(const uint8_t* src, size_t size,
                std::vector<py::ssize_t> s, std::vector<py::ssize_t> st)
        : shape(std::move(s)), strides(std::move(st)) {
        if (src != nullptr && size > 0) {
            data.assign(src, src + size);
        }
    }
};

py::memoryview make_owned_view(const uint8_t* src, size_t size,
                               std::vector<py::ssize_t> shape,
                               std::vector<py::ssize_t> strides) {
    return py::memoryview(py::cast(OwnedBuffer(src, size, std::move(shape), std::move(strides))));
}

py::memoryview make_empty_view(std::vector<py::ssize_t> shape,
                               std::vector<py::ssize_t> strides) {
    return py::memoryview(py::cast(OwnedBuffer(nullptr, 0, std::move(shape), std::move(strides))));
}

} // namespace

std::unordered_map<crp_handle, py::function> g_callbacks;

static bool py_is_finalizing() {
#if PY_VERSION_HEX >= 0x030D0000
    return Py_IsFinalizing() != 0;
#else
    return _Py_IsFinalizing() != 0;
#endif
}

void py_callback(int event, void* data, void* user_data) {
    if (!Py_IsInitialized() || py_is_finalizing()) {
        return;
    }
    py::gil_scoped_acquire gil;
    try {
        auto it = g_callbacks.find((crp_handle) user_data);
        if (it == g_callbacks.end() || it->second.is_none()) {
            return;
        }
        py::function cb = it->second;

        if (event == CRP_EV_NEW_FRAME) {
            if (data == nullptr) {
                return;
            }
            Frame* frame = (Frame*) data;
            py::dict obj;
            obj["width"] = frame->width;
            obj["height"] = frame->height;
            obj["format"] = frame->format;
            if (frame->format == CRP_YUV420P) {
                py::list planes;
                for (int i = 0; i < 3; i++) {
                    py::ssize_t plane_h = frame->height >> !!i;
                    py::ssize_t plane_w = frame->width >> !!i;
                    py::ssize_t stride = frame->stride[i];
                    if (frame->data[i] != nullptr && stride > 0 && plane_h > 0 && plane_w > 0 && stride >= plane_w) {
                        size_t buf_size = static_cast<size_t>(stride) * static_cast<size_t>(plane_h);
                        planes.append(make_owned_view(
                            frame->data[i], buf_size, {plane_h, plane_w}, {stride, 1}));
                    } else {
                        planes.append(make_empty_view({0, 0}, {1, 1}));
                    }
                }
                obj["data"] = planes;
            } else if (frame->format == CRP_NV12 || frame->format == CRP_NV21) {
                py::list planes;
                for (int i = 0; i < 2; i++) {
                    py::ssize_t plane_h = frame->height >> !!i;
                    py::ssize_t plane_w = frame->width >> !!i;
                    py::ssize_t stride = frame->stride[i];
                    py::ssize_t channels = i + 1;
                    if (frame->data[i] != nullptr && stride > 0 && plane_h > 0 && plane_w > 0 && stride >= plane_w * channels) {
                        size_t buf_size = static_cast<size_t>(stride) * static_cast<size_t>(plane_h);
                        planes.append(make_owned_view(
                            frame->data[i], buf_size, {plane_h, plane_w, channels}, {stride, channels, 1}));
                    } else {
                        planes.append(make_empty_view({0, 0, channels}, {channels, channels, 1}));
                    }
                }
                obj["data"] = planes;
            } else {
                py::ssize_t pb = frame->format >= CRP_RGB24 && frame->format <= CRP_BGR24 ? 3 : 4;
                py::ssize_t stride = frame->stride[0];
                if (frame->data[0] != nullptr && stride > 0 && frame->height > 0 && frame->width > 0 && stride >= static_cast<py::ssize_t>(frame->width) * pb) {
                    size_t buf_size = static_cast<size_t>(stride) * static_cast<size_t>(frame->height);
                    obj["data"] = make_owned_view(
                        frame->data[0], buf_size, {frame->height, frame->width, pb}, {stride, pb, 1});
                } else {
                    obj["data"] = make_empty_view({0, 0, pb}, {pb, pb, 1});
                }
            }
            obj["pts"] = frame->pts;
            cb(event, obj);
        } else if (event == CRP_EV_NEW_AUDIO) {
            if (data == nullptr) {
                return;
            }
            Frame* frame = (Frame*) data;
            py::dict obj;
            obj["sample_rate"] = frame->sample_rate;
            obj["channels"] = frame->channels;
            obj["format"] = frame->format;
            if (frame->data[0] != nullptr && frame->stride[0] > 0) {
                size_t buf_size = static_cast<size_t>(frame->stride[0]);
                obj["data"] = make_owned_view(
                    frame->data[0], buf_size, {static_cast<py::ssize_t>(buf_size)}, {1});
            } else {
                obj["data"] = make_empty_view({0}, {1});
            }
            obj["pts"] = frame->pts;
            cb(event, obj);
        } else if (event == CRP_EV_VIDEO_EXTRADATA || event == CRP_EV_AUDIO_EXTRADATA) {
            if (data == nullptr) {
                return;
            }
            EventData* ed = (EventData*) data;
            if (ed->extra_data.data != nullptr && ed->extra_data.size > 0) {
                size_t sz = static_cast<size_t>(ed->extra_data.size);
                auto view = make_owned_view(
                    ed->extra_data.data, sz, {static_cast<py::ssize_t>(sz)}, {1});
                cb(event, view);
            } else {
                cb(event, make_empty_view({0}, {1}));
            }
        } else {
            py::object ev_data = data != nullptr
                ? py::object(py::int_(reinterpret_cast<intptr_t>(data)))
                : py::none();
            cb(event, ev_data);
        }
    } catch (py::error_already_set& e) {
        e.discard_as_unraisable("py_callback");
    } catch (...) {
    }
}

PYBIND11_MODULE(extension, m) {
    py::class_<OwnedBuffer>(m, "_Buffer", py::buffer_protocol())
        .def_buffer([](OwnedBuffer& b) -> py::buffer_info {
            static uint8_t empty_byte = 0;
            void* ptr = b.data.empty() ? static_cast<void*>(&empty_byte) : static_cast<void*>(b.data.data());
            return py::buffer_info(
                ptr,
                sizeof(uint8_t),
                py::format_descriptor<uint8_t>::format(),
                static_cast<py::ssize_t>(b.shape.size()),
                b.shape,
                b.strides,
                true
            );
        });

    m.def("create", &crp_create, py::return_value_policy::reference);

    m.def("destroy", [](crp_handle handle) {
        if (handle == nullptr) {
            return;
        }
        {
            py::gil_scoped_release release;
            crp_destroy(handle);
        }
        g_callbacks.erase(handle);
    });

    m.def("auth", [](crp_handle handle, const char* username, const char* password, bool is_md5) {
        if (handle == nullptr) {
            return;
        }
        crp_auth(handle, username, password, is_md5);
    });

    m.def("play", [](crp_handle handle, const char* url, py::dict option, const py::function &callback) {
        if (handle == nullptr) {
            return;
        }
        Option opt{};
        if (option.contains("transport")) {
            opt.transport = option["transport"].cast<int>();
        }
        if (option.contains("width")) {
            opt.video.width = option["width"].cast<int>();
        }
        if (option.contains("height")) {
            opt.video.height = option["height"].cast<int>();
        }
        if (option.contains("video_format")) {
            opt.video.format = option["video_format"].cast<int>();
        }
        if (option.contains("hw_device")) {
            std::string hw_device = option["hw_device"].cast<std::string>();
            strncpy(opt.video.hw_device, hw_device.c_str(), sizeof(opt.video.hw_device) - 1);
            opt.video.hw_device[sizeof(opt.video.hw_device) - 1] = '\0';
        }
        if (option.contains("enable_audio")) {
            opt.enable_audio = option["enable_audio"].cast<bool>();
        }
        if (option.contains("sample_rate")) {
            opt.audio.sample_rate = option["sample_rate"].cast<int>();
        }
        if (option.contains("channels")) {
            opt.audio.channels = option["channels"].cast<int>();
        }
        if (option.contains("audio_format")) {
            opt.audio.format = option["audio_format"].cast<int>();
        }
        if (option.contains("timeout")) {
            opt.timeout = option["timeout"].cast<int64_t>();
        }
        if (g_callbacks.find(handle) != g_callbacks.end()) {
            py::gil_scoped_release release;
            crp_stop(handle);
        }
        g_callbacks[handle] = callback;
        {
            py::gil_scoped_release release;
            crp_play(handle, url, &opt, py_callback, handle);
        }
    });

    m.def("replay", [](crp_handle handle) {
        if (handle == nullptr) {
            return;
        }
        py::gil_scoped_release release;
        crp_replay(handle);
    });

    m.def("stop", [](crp_handle handle) {
        if (handle == nullptr) {
            return;
        }
        py::gil_scoped_release release;
        crp_stop(handle);
    });

    m.def("version_code", &crp_version_code);

    m.def("version_str", &crp_version_str);
}
