/*
 * Prints an OLT's identity through the northbound C API.
 *   cc -std=c99 $(pkg-config --cflags pai) pai_info.c $(pkg-config --libs pai) -o pai-info
 *   pai-info <driver name or .so path> [key=value ...]
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>

#include <pai/pai.h>

#define MAX_KV 16

int main(int argc, char **argv) {
    static const pai_attr_id_t ids[] = {PAI_OLT_ATTR_VENDOR, PAI_OLT_ATTR_MODEL};
    static const char *const names[] = {"vendor", "model"};
    pai_kv_t kv[MAX_KV];
    char keys[MAX_KV][64];
    pai_attribute_t attr;
    pai_handle_t *h;
    uint32_t n = 0, i;
    int arg;

    if (argc < 2) {
        fprintf(stderr, "usage: %s <driver> [key=value ...]\n", argv[0]);
        return 2;
    }
    for (arg = 2; arg < argc && n < MAX_KV; ++arg) {
        const char *eq = strchr(argv[arg], '=');
        size_t len = eq ? (size_t)(eq - argv[arg]) : 0;
        if (!eq || len >= sizeof keys[n]) continue;
        memcpy(keys[n], argv[arg], len);
        keys[n][len] = '\0';
        kv[n].key = keys[n];
        kv[n].value = eq + 1;
        ++n;
    }
    if (pai_open(argv[1], n, kv, &h) != PAI_STATUS_SUCCESS) {
        fprintf(stderr, "pai_open: %s\n", pai_last_error());
        return 1;
    }
    printf("driver: %s\n", pai_driver_name(h));
    for (i = 0; i < sizeof ids / sizeof ids[0]; ++i) {
        memset(&attr, 0, sizeof attr);
        attr.id = ids[i];
        if (pai_get(h, pai_olt(h), 1, &attr) == PAI_STATUS_SUCCESS) printf("%s: %s\n", names[i], attr.value.chardata);
    }
    pai_close(h);
    return 0;
}
