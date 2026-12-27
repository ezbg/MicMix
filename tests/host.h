// Just enough of Windows to compile the extracted audio code natively.
#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>
typedef long long LONG64; typedef int LONG; typedef unsigned DWORD; typedef void* HANDLE; typedef void* LPVOID;
#define WINAPI
#define TRUE 1
#define FALSE 0
#define INFINITE 0xffffffffu
#define WAIT_TIMEOUT 258
static uint64_t g_now = 100000;
static uint64_t GetTickCount64() { return g_now; }
static void InterlockedIncrement(volatile LONG* p) { *p = *p + 1; }
static void InterlockedExchange64(volatile LONG64* p, LONG64 v) { *p = v; }
static HANDLE CreateEventW(void*, int, int, void*) { return nullptr; }
static HANDLE CreateThread(void*, int, DWORD (*)(LPVOID), void*, int, void*) { return nullptr; }
static void SetEvent(HANDLE) {} static void CloseHandle(HANDLE) {}
static DWORD WaitForSingleObject(HANDLE, DWORD) { return 0; }
static bool g_inAudioEngine = true;
struct AEffect { int unused; }; struct Panel;
#include "shared.inc"
struct SharedFile { MMShared* sh = nullptr; bool writable = true; bool open(bool, bool) { return false; } };
#include "alive.inc"
#include "dsp.inc"
#include "plugin.inc"

static unsigned seed = 1;
static float rnd() { seed = seed * 1664525u + 1013904223u; return (float)(int32_t)seed / 2147483648.f; }
