/*
 * GPU die temperature from the System Management Controller (AppleSMC).
 * Reading sensors is allowed for unprivileged users.
 *
 * Apple Silicon exposes several GPU sensors whose four-character keys start
 * with "Tg" (e.g. Tg0C, Tg0D...). We discover them once at start-up and
 * report their average and maximum.
 *
 * SPDX-License-Identifier: MIT
 */
#include "mpstop.h"

#include <IOKit/IOKitLib.h>
#include <string.h>

typedef struct { char major, minor, build, reserved; uint16_t release; } smc_vers_t;
typedef struct { uint16_t version, length; uint32_t cpu, gpu, mem; } smc_plimit_t;
typedef struct { uint32_t size, type; char attributes; } smc_keyinfo_t;
typedef struct {
    uint32_t key;
    smc_vers_t vers;
    smc_plimit_t plimit;
    smc_keyinfo_t info;
    char result, status, cmd;
    uint32_t data32;
    uint8_t bytes[32];
} smc_param_t;

_Static_assert(sizeof(smc_param_t) == 80, "AppleSMC parameter block must be 80 bytes");

enum { SMC_READ = 5, SMC_BY_INDEX = 8, SMC_KEYINFO = 9 };

#define MAX_SENSORS 64
static io_connect_t g_conn = IO_OBJECT_NULL;
static uint32_t g_keys[MAX_SENSORS];
static smc_keyinfo_t g_info[MAX_SENSORS];
static int g_n;

static uint32_t fourcc(const char *s) {
    return ((uint32_t)(uint8_t)s[0] << 24) | ((uint32_t)(uint8_t)s[1] << 16) |
           ((uint32_t)(uint8_t)s[2] << 8) | (uint32_t)(uint8_t)s[3];
}

static int smc_call(smc_param_t *in, smc_param_t *out) {
    size_t outsz = sizeof(*out);
    memset(out, 0, sizeof(*out));
    kern_return_t kr = IOConnectCallStructMethod(g_conn, 2, in, sizeof(*in), out, &outsz);
    return (kr == KERN_SUCCESS && out->result == 0) ? 0 : -1;
}

static int read_key(uint32_t key, const smc_keyinfo_t *info, uint8_t bytes[32]) {
    smc_param_t in = {0}, out;
    in.key = key;
    in.info = *info;
    in.cmd = SMC_READ;
    if (smc_call(&in, &out) != 0) return -1;
    memcpy(bytes, out.bytes, 32);
    return 0;
}

static int key_info(uint32_t key, smc_keyinfo_t *info) {
    smc_param_t in = {0}, out;
    in.key = key;
    in.cmd = SMC_KEYINFO;
    if (smc_call(&in, &out) != 0) return -1;
    *info = out.info;
    return 0;
}

int smc_init(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSMC"));
    if (!svc) return -1;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &g_conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) return -1;

    smc_keyinfo_t ki;
    uint8_t b[32];
    if (key_info(fourcc("#KEY"), &ki) != 0 || read_key(fourcc("#KEY"), &ki, b) != 0) return -1;
    uint32_t nkeys = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];

    for (uint32_t i = 0; i < nkeys && g_n < MAX_SENSORS; i++) {
        smc_param_t in = {0}, out;
        in.cmd = SMC_BY_INDEX;
        in.data32 = i;
        if (smc_call(&in, &out) != 0) continue;
        uint32_t key = out.key;
        if ((key >> 24) != 'T' || ((key >> 16) & 0xff) != 'g') continue;
        if (key_info(key, &ki) != 0 || ki.type != fourcc("flt ") || ki.size != 4) continue;
        g_keys[g_n] = key;
        g_info[g_n] = ki;
        g_n++;
    }
    return g_n > 0 ? 0 : -1;
}

void smc_sample(gpu_sample_t *s) {
    if (!g_conn || g_n == 0) return;
    double sum = 0, max = 0;
    int n = 0;
    for (int i = 0; i < g_n; i++) {
        uint8_t b[32];
        if (read_key(g_keys[i], &g_info[i], b) != 0) continue;
        float f;
        memcpy(&f, b, sizeof(f));
        if (!(f > 5.0f && f < 150.0f)) continue; /* skip idle/garbage sensors */
        sum += f;
        if (f > max) max = f;
        n++;
    }
    if (n > 0) {
        s->has_temp = true;
        s->temp_c = sum / n;
        s->temp_max_c = max;
    }
}

void smc_shutdown(void) {
    if (g_conn) IOServiceClose(g_conn);
    g_conn = IO_OBJECT_NULL;
}
