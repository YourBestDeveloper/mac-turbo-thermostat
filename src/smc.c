#include "smc.h"
#include <string.h>

/* Layout used by the AppleSMC user client (selector 2), as in smcFanControl. */
enum { KERNEL_INDEX_SMC = 2, SMC_CMD_READ_BYTES = 5, SMC_CMD_READ_INDEX = 8, SMC_CMD_READ_KEYINFO = 9 };

typedef struct { char major, minor, build, reserved[1]; uint16_t release; } smc_vers_t;
typedef struct { uint16_t version, length; uint32_t cpuPLimit, gpuPLimit, memPLimit; } smc_plimit_t;
typedef struct { uint32_t dataSize, dataType; char dataAttributes; } smc_keyinfo_t;
typedef struct {
    uint32_t key;
    smc_vers_t vers;
    smc_plimit_t pLimitData;
    smc_keyinfo_t keyInfo;
    char result, status, data8;
    uint32_t data32;
    unsigned char bytes[32];
} smc_keydata_t;

static uint32_t k2u(const char *k) {
    return ((uint32_t)(unsigned char)k[0] << 24) | ((uint32_t)(unsigned char)k[1] << 16) |
           ((uint32_t)(unsigned char)k[2] << 8) | (uint32_t)(unsigned char)k[3];
}
static void u2k(uint32_t v, char out[5]) {
    out[0] = (char)(v >> 24); out[1] = (char)(v >> 16); out[2] = (char)(v >> 8); out[3] = (char)v; out[4] = 0;
}

static bool call(smc_t *s, smc_keydata_t *in, smc_keydata_t *out) {
    size_t outsz = sizeof *out;
    kern_return_t kr = IOConnectCallStructMethod(s->conn, KERNEL_INDEX_SMC, in, sizeof *in, out, &outsz);
    return kr == KERN_SUCCESS && out->result == 0;
}

bool smc_open(smc_t *s) {
    s->conn = 0;
    io_service_t svc = IOServiceGetMatchingService(MACH_PORT_NULL /* default main port */, IOServiceMatching("AppleSMC"));
    if (!svc) return false;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &s->conn);
    IOObjectRelease(svc);
    return kr == KERN_SUCCESS;
}

void smc_close(smc_t *s) {
    if (s->conn) IOServiceClose(s->conn);
    s->conn = 0;
}

static bool keyinfo(smc_t *s, uint32_t key, smc_keyinfo_t *ki) {
    smc_keydata_t in, out;
    memset(&in, 0, sizeof in); memset(&out, 0, sizeof out);
    in.key = key;
    in.data8 = SMC_CMD_READ_KEYINFO;
    if (!call(s, &in, &out)) return false;
    *ki = out.keyInfo;
    return true;
}

static bool read_bytes(smc_t *s, const char *key, smc_keyinfo_t *ki, unsigned char bytes[32]) {
    uint32_t k = k2u(key);
    if (!keyinfo(s, k, ki) || ki->dataSize == 0 || ki->dataSize > 32) return false;
    smc_keydata_t in, out;
    memset(&in, 0, sizeof in); memset(&out, 0, sizeof out);
    in.key = k;
    in.keyInfo.dataSize = ki->dataSize;
    in.data8 = SMC_CMD_READ_BYTES;
    if (!call(s, &in, &out)) return false;
    memcpy(bytes, out.bytes, 32);
    return true;
}

bool smc_key_type(smc_t *s, const char *key, char type[5], uint32_t *size) {
    smc_keyinfo_t ki;
    if (!keyinfo(s, k2u(key), &ki)) return false;
    u2k(ki.dataType, type);
    if (size) *size = ki.dataSize;
    return true;
}

bool smc_read_double(smc_t *s, const char *key, double *out) {
    smc_keyinfo_t ki;
    unsigned char b[32];
    if (!read_bytes(s, key, &ki, b)) return false;
    char t[5];
    u2k(ki.dataType, t);
    uint32_t n = ki.dataSize;
    if (!strcmp(t, "sp78") && n == 2) { *out = (int16_t)((b[0] << 8) | b[1]) / 256.0; return true; }
    if (!strcmp(t, "fpe2") && n == 2) { *out = ((b[0] << 8) | b[1]) / 4.0; return true; }
    if (!strcmp(t, "flt ") && n == 4) { float f; memcpy(&f, b, 4); *out = f; return true; } /* little-endian */
    if (!strcmp(t, "ui8 ") && n == 1) { *out = b[0]; return true; }
    if (!strcmp(t, "ui16") && n == 2) { *out = (b[0] << 8) | b[1]; return true; }
    if (!strcmp(t, "ui32") && n == 4) { *out = ((uint32_t)b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3]; return true; }
    if (!strcmp(t, "si8 ") && n == 1) { *out = (int8_t)b[0]; return true; }
    if (!strcmp(t, "si16") && n == 2) { *out = (int16_t)((b[0] << 8) | b[1]); return true; }
    return false;
}

uint32_t smc_key_count(smc_t *s) {
    double v;
    return smc_read_double(s, "#KEY", &v) ? (uint32_t)v : 0;
}

bool smc_key_at(smc_t *s, uint32_t index, char key[5]) {
    smc_keydata_t in, out;
    memset(&in, 0, sizeof in); memset(&out, 0, sizeof out);
    in.data8 = SMC_CMD_READ_INDEX;
    in.data32 = index;
    if (!call(s, &in, &out)) return false;
    u2k(out.key, key);
    return true;
}
