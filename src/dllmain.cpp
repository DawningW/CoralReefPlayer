#if defined(_WIN32) || defined(WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#endif

#include "version.h"
#include "coralreefplayer.h"
#include "StreamPuller.h"

crp_handle crp_create(void)
{
    try
    {
        return new StreamPuller();
    }
    catch (...)
    {
        return nullptr;
    }
}

void crp_destroy(crp_handle handle)
{
    if (!handle)
        return;
    try
    {
        StreamPuller* player = static_cast<StreamPuller*>(handle);
        delete player;
    }
    catch (...)
    {
    }
}

void crp_auth(crp_handle handle, const char* username, const char* password, bool is_md5)
{
    if (!handle)
        return;
    try
    {
        StreamPuller* player = static_cast<StreamPuller*>(handle);
        player->authenticate(username, password, is_md5);
    }
    catch (...)
    {
    }
}

void crp_play(crp_handle handle, const char* url, struct Option* option, crp_callback callback, void* user_data)
{
    if (!handle)
        return;
    try
    {
        StreamPuller* player = static_cast<StreamPuller*>(handle);
        player->start(url, option, callback, user_data);
    }
    catch (...)
    {
    }
}

void crp_replay(crp_handle handle)
{
    if (!handle)
        return;
    try
    {
        StreamPuller* player = static_cast<StreamPuller*>(handle);
        player->restart();
    }
    catch (...)
    {
    }
}

void crp_stop(crp_handle handle)
{
    if (!handle)
        return;
    try
    {
        StreamPuller* player = static_cast<StreamPuller*>(handle);
        player->stop();
    }
    catch (...)
    {
    }
}

int crp_version_code(void)
{
    return CRP_VER_MAJOR * 1000 + CRP_VER_MINOR;
}

const char* crp_version_str(void)
{
    return CRP_VER_STR;
}

#if defined(_WIN32) || defined(WIN32)
BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
    (void)hModule;
    (void)lpReserved;
    switch (ul_reason_for_call)
    {
        case DLL_PROCESS_ATTACH:
        case DLL_THREAD_ATTACH:
        case DLL_THREAD_DETACH:
        case DLL_PROCESS_DETACH:
            break;
    }
    return TRUE;
}
#endif
