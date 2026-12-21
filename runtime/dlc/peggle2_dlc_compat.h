// Compatibility shim for porting runtime/dlc/ (adapted from ChanseyIsTheBest/peggle2-nx, GPL-3.0)
// onto Peggle2Recomp's XenonRecomp runtime without ReXGlue.
#pragma once

#include "runtime.h"
#include "settings.h"

#include <cstdlib>
#include <cstring>
#include <string>

#include <fmt/format.h>

#define REX_FUNC(name) PPC_FUNC(name)
#define REX_HOOK_RAW(name) PPC_FUNC(name)

#define REXLOG_INFO(...)  Log("%s", fmt::format(__VA_ARGS__).c_str())
#define REXLOG_WARN(...)  Log("%s", fmt::format(__VA_ARGS__).c_str())
#define REXLOG_ERROR(...) Log("%s", fmt::format(__VA_ARGS__).c_str())
#define REXLOG_DEBUG(...) Log("%s", fmt::format(__VA_ARGS__).c_str())

namespace peggle2::dlc_cvar
{
inline bool EnvBool(const char* name, bool def)
{
    if (const char* v = std::getenv(name))
        return std::strcmp(v, "0") != 0 && std::strcmp(v, "false") != 0 && std::strcmp(v, "FALSE") != 0;
    return def;
}
inline std::string EnvString(const char* name, const char* def)
{
    if (const char* v = std::getenv(name)) return std::string(v);
    return std::string(def ? def : "");
}
} // namespace peggle2::dlc_cvar

#define REXCVAR_DEFINE_BOOL(name, def, group, desc) \
    bool g_cvar_##name = peggle2::dlc_cvar::EnvBool(#name, (def))
#define REXCVAR_DEFINE_STRING(name, def, group, desc) \
    std::string g_cvar_##name = peggle2::dlc_cvar::EnvString(#name, (def))
#define REXCVAR_DECLARE(type, name) \
    extern type g_cvar_##name
#define REXCVAR_GET(name) (g_cvar_##name)
