#include "coralreefplayer.h"
#include <stddef.h>
#include <stdio.h>
#include <string.h>

static void dummy_c_callback(int event, void* data, void* user_data)
{
    (void)event;
    (void)data;
    (void)user_data;
}

int run_c_abi_tests(void)
{
    /* Verify strict C11 prototypes with explicit (void) parameter lists */
    crp_handle (*fn_create)(void) = crp_create;
    void (*fn_destroy)(crp_handle) = crp_destroy;
    void (*fn_auth)(crp_handle, const char*, const char*, bool) = crp_auth;
    void (*fn_play)(crp_handle, const char*, struct Option*, crp_callback, void*) = crp_play;
    void (*fn_replay)(crp_handle) = crp_replay;
    void (*fn_stop)(crp_handle) = crp_stop;
    int (*fn_version_code)(void) = crp_version_code;
    const char* (*fn_version_str)(void) = crp_version_str;

    int ver_code = fn_version_code();
    const char* ver_str = fn_version_str();
    if (ver_code <= 0 || ver_str == NULL || ver_str[0] == '\0')
    {
        fprintf(stderr, "[C ABI] invalid version info: code=%d\n", ver_code);
        return 1;
    }

    /* Verify null-handle safety across all C entry points */
    fn_destroy(NULL);
    fn_stop(NULL);
    fn_replay(NULL);
    fn_auth(NULL, "user", "pass", false);
    fn_auth(NULL, NULL, NULL, true);
    fn_play(NULL, "http://127.0.0.1:1/", NULL, dummy_c_callback, NULL);
    fn_play(NULL, NULL, NULL, NULL, NULL);

    /* Verify C11 struct/union layout and anonymous member access */
    struct Option opt;
    memset(&opt, 0, sizeof(opt));
    opt.transport = CRP_TCP;
    opt.video.width = CRP_WIDTH_AUTO;
    opt.video.height = CRP_HEIGHT_AUTO;
    opt.video.format = CRP_YUV420P;
    opt.enable_audio = true;
    opt.audio.sample_rate = 0;
    opt.audio.channels = 0;
    opt.audio.format = CRP_S16;
    opt.timeout = 500;

    union EventData ev;
    memset(&ev, 0, sizeof(ev));
    ev.frame.width = 16;
    ev.frame.height = 16;
    if (ev.frame.sample_rate != 16 || ev.frame.channels != 16)
    {
        fprintf(stderr, "[C ABI] union Frame layout mismatch\n");
        return 2;
    }

    /* Create and exercise a live handle from pure C */
    crp_handle handle = fn_create();
    if (handle == NULL)
    {
        fprintf(stderr, "[C ABI] crp_create returned NULL\n");
        return 3;
    }

    fn_auth(handle, NULL, NULL, false);
    fn_auth(handle, "alice", "secret", true);
    fn_play(handle, NULL, &opt, dummy_c_callback, NULL);
    fn_play(handle, "unsupported://example", &opt, dummy_c_callback, NULL);
    fn_replay(handle);
    fn_stop(handle);
    fn_destroy(handle);

    return 0;
}
