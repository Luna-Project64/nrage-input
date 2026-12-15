#pragma once
#include <stddef.h>
#include <stdint.h>

// WinEscape API exposed to plugins.
//
// A plugin that exports
//     void CALL LunaRegisterWinEscapeApi(const LunaWinEscapeApi* api);
// receives this table right after it is loaded (before PluginLoaded is called).
// The table is only valid for the duration of the call, plugins must copy it.
// All strings are UTF-8. Every callback may be called from the UI thread only.
//
// Dialog callbacks write their result to a caller-provided buffer and return the
// length of the result in bytes, excluding the terminating NUL. 0 means the dialog
// was cancelled (or failed). If the result does not fit into outSize (including NUL),
// nothing is written and the required length is still returned.

#pragma pack(push, 8)
struct LunaWinEscapeFilter
{
    const char* name;       // e.g. "N64 ROMs"
    const char* extensions; // e.g. "*.z64;*.n64"
};

struct LunaWinEscapeApi
{
    uint32_t size; // sizeof(LunaWinEscapeApi) of the host, for forward compatibility

    void (*OpenNativeFor)(const char* path);

    size_t (*OpenFileDialog)(void* hwndOwner, int32_t fileMustExist,
        const LunaWinEscapeFilter* filters, int32_t filtersCount, const char* initialDir,
        char* out, size_t outSize);

    size_t (*SaveFileDialog)(void* hwndOwner,
        const LunaWinEscapeFilter* filters, int32_t filtersCount,
        const char* defaultName, const char* initialDir,
        char* out, size_t outSize);

    size_t (*ChooseDirectory)(void* hwndOwner, const wchar_t* title, const char* initialDir,
        char* out, size_t outSize);
};
#pragma pack(pop)
