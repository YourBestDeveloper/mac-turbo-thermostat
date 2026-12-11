/* Minimal AppleSMC reader (Intel Macs). Read-only; no root required. */
#ifndef SMC_H
#define SMC_H
#include <IOKit/IOKitLib.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    io_connect_t conn;
} smc_t;

bool smc_open(smc_t *s);
void smc_close(smc_t *s);

/* Read key as a number (sp78, flt, fpe2, ui8/16/32, si8/16...). false if the
 * key is missing or of an unsupported type. */
bool smc_read_double(smc_t *s, const char *key, double *out);

/* Raw access for probing. */
uint32_t smc_key_count(smc_t *s);
bool smc_key_at(smc_t *s, uint32_t index, char key[5]);
bool smc_key_type(smc_t *s, const char *key, char type[5], uint32_t *size);
#endif
