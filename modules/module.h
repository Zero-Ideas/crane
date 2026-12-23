#pragma once
/* The Crane module ABI, version 1. A module is a shared library the launcher installs and the desktop attaches to.
 * It exports exactly one function, crane_module, and everything crosses the boundary as plain C: integers, UTF-8
 * strings and function pointers. Each binary links its own static C runtime and therefore its own heap, so neither
 * side ever frees, resizes or keeps memory the other allocated. The CraneHost given to attach stays valid and
 * unchanged until detach returns; other strings passed in are valid only during the call; strings a module
 * returns stay valid until its next call on the same thread or until detach. menu, draw and detach run on the
 * host's UI thread; command may run on any thread.
 *
 * Dear ImGui is compiled into every module from the same sources as the desktop. The host hands over its context
 * and its allocator, and the module refuses to attach when the version or the data layout differs. */
#include <stddef.h>
#include <stdint.h>

#define CRANE_MODULE_ABI 1u

#ifdef _WIN32
#define CRANE_MODULE_EXPORT __declspec(dllexport)
#else
#define CRANE_MODULE_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CraneHost {
    uint32_t abi;                /* CRANE_MODULE_ABI */
    uint32_t size;               /* sizeof(CraneHost). Fields are only ever appended */
    /* Dear ImGui. imguiContext is NULL for command-only hosts (the launcher CLI); menu and draw are never called then. */
    void* imguiContext;
    void* (*imguiAlloc)(size_t bytes, void* user);
    void (*imguiFree)(void* block, void* user);
    void* imguiAllocUser;
    const char* imguiVersion;    /* IMGUI_VERSION of the host */
    uint32_t imguiLayout[6];     /* sizeof ImGuiIO, ImGuiStyle, ImVec2, ImVec4, ImDrawVert, ImDrawIdx */
    const char* featureHome;     /* the launcher root: features.json, module data (apps, networks, ...) */
    const char* engineHome;      /* the Crane engine profile the module may call over IPC */
    void* user;
    int (*featureActive)(void* user, const char* id);   /* 1 when that feature is installed and enabled */
    /* Runs another feature's launcher command, with the same arguments and reply as CraneModule.command. The
     * reply belongs to the host and stays valid until the next call on the same thread. */
    int (*run)(void* user, const char* args, const char** result);
} CraneHost;

typedef struct CraneModule {
    uint32_t abi;                /* CRANE_MODULE_ABI */
    uint32_t size;               /* sizeof(CraneModule) */
    const char* id;              /* the feature id in the release set, such as "packages" */
    const char* title;           /* its tab in the desktop (and, for hosts without tabs, its menu) */
    /* 0 on success. On failure lastError explains why and the host must not call anything but lastError. */
    int (*attach)(const CraneHost* host);
    const char* (*lastError)(void);
    void (*menu)(void);          /* items inside the host's BeginMenu(title) */
    void (*draw)(void);          /* the module's own windows, once per frame inside NewFrame/Render */
    /* args: a JSON array of strings, the launcher command line. Returns 0 and sets *result to
     * {"ok":true,"result":...} or nonzero with {"ok":false,"error":"..."}. *result is module-owned. */
    int (*command)(const char* args, const char** result);
    void (*detach)(void);        /* joins the module's threads. The host unloads the library afterwards */
    /* Appended: the module's page, drawn inside the host's current window when its tab is selected. The host
     * calls draw every frame as well, for background work and popups. NULL, or absent when size is smaller:
     * the module only has menu and draw. */
    void (*page)(void);
} CraneModule;

typedef const CraneModule* (*CraneModuleEntry)(uint32_t abi);
/* Returns NULL when the module does not speak that ABI version. */
CRANE_MODULE_EXPORT const CraneModule* crane_module(uint32_t abi);

#ifdef __cplusplus
}
#endif
