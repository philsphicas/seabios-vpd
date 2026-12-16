// SPDX-License-Identifier: MIT
// Compile the patched SMBIOS measurement; fake only its allocation and hashing.
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Exit normally on assertion failure so failures do not dump core.
#define assert(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "SMBIOS assertion failed: %s\n", #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

#define __TYPES_H
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#define PACKED __attribute__((packed))
#include "std/smbios.h"
#include "std/tcg.h"

#define DEBUG_tcg 20
static u32 fallbacks;
#define dprintf(level, ...) ((level) == 1 ? (void)fallbacks++ : (void)0)

static const u8 *tables;
static u32 tables_len;
static u8 measured[4096];
static u32 measured_len, hashes, events, allocations;
static int allocation_fails;

static void *
smbios_get_tables(u32 *length)
{
    *length = tables_len;
    return (void *)tables;
}

static void *
malloc_tmp(u32 size)
{
    if (allocation_fails)
        return NULL;
    allocations++;
    return malloc(size);
}

static void
release(void *data)
{
    if (data)
        allocations--;
    free(data);
}
#define free release

static void
sha1(const u8 *data, u32 length, u8 *hash)
{
    assert(length <= sizeof(measured));
    memcpy(measured, data, length);
    measured_len = length;
    memset(hash, 0xa5, SHA1_BUFSIZE);
    hashes++;
}

static void
tpm_add_measurement_to_log(u32 pcr, u32 type, const char *event, u32 event_length,
                           const u8 *data, u32 data_length)
{
    const struct pcctes *pcctes = (const void *)event;
    assert(pcr == 1 && type == EV_EVENT_TAG);
    assert(event_length == sizeof(*pcctes) && (const void *)data == event);
    assert(data_length == sizeof(*pcctes));
    assert(pcctes->eventid == 1 && pcctes->eventdatasize == SHA1_BUFSIZE);
    assert(pcctes->digest[0] == 0xa5 && pcctes->digest[SHA1_BUFSIZE - 1] == 0xa5);
    events++;
}

#include "smbios-functions.h"

struct table {
    u8 bytes[2048];
    u32 len;
};

static void
add(struct table *t, u8 type, const void *fields, u8 fields_len,
    const char *const *strings, u32 count)
{
    struct smbios_structure_header header = {
        .type = type, .length = sizeof(header) + fields_len, .handle = 0x100 + type,
    };
    assert(t->len + sizeof(header) + fields_len + 2 <= sizeof(t->bytes));
    memcpy(&t->bytes[t->len], &header, sizeof(header));
    if (fields_len)
        memcpy(&t->bytes[t->len + sizeof(header)], fields, fields_len);
    t->len += sizeof(header) + fields_len;
    for (u32 i = 0; i < count; i++) {
        u32 n = strlen(strings[i]) + 1;
        assert(t->len + n + 1 <= sizeof(t->bytes));
        memcpy(&t->bytes[t->len], strings[i], n);
        t->len += n;
    }
    if (!count)
        t->bytes[t->len++] = 0;
    t->bytes[t->len++] = 0;
}

static void
add_type_1(struct table *t, u8 serial_index, u8 uuid, const char *const *strings,
           u32 count)
{
    struct smbios_type_1 t1 = {
        .manufacturer_str = 1, .product_name_str = 2,
        .serial_number_str = serial_index, .wake_up_type = 6, .sku_number_str = 4,
    };
    memset(t1.uuid, uuid, sizeof(t1.uuid));
    add(t, 1, (const u8 *)&t1 + sizeof(t1.header), sizeof(t1) - sizeof(t1.header),
        strings, count);
}

struct machine {
    const char *bios_version, *serial, *sku;
    u8 uuid, cpus, memory_gib;
};

// A table like QEMU's, and the copy of it the normalized build measures.
static void
build(struct table *t, const struct machine *m, int normalized)
{
    const u8 fields[] = {1, 2, 0x00, 0xe8, 3, 0};
    const char *bios[] = {"SeaBIOS", m->bios_version, "04/01/2014"};
    const char *system[] = {"Example", "Product", normalized ? "-" : m->serial, m->sku};
    const char *board[] = {"Example", "Product"};
    const char *cpu[] = {"CPU 0", "QEMU"};
    const char *dimm[] = {"DIMM 0", "QEMU"};
    const u8 memory[] = {m->memory_gib, m->cpus, 0x40, 0, 0, 0, 0};
    t->len = 0;
    add(t, 0, fields, sizeof(fields), bios, 3);
    add_type_1(t, 3, normalized ? 0 : m->uuid, system, 4);
    add(t, 2, fields, 2, board, 2);
    add(t, 3, fields, 4, NULL, 0);
    for (u8 i = 0; !normalized && i < m->cpus; i++)
        add(t, 4, memory, sizeof(memory), cpu, 2);
    if (!normalized) {
        add(t, 16, memory, sizeof(memory), NULL, 0);
        for (u8 i = 0; i < m->memory_gib; i++)
            add(t, 17, memory, sizeof(memory), dimm, 2);
        add(t, 19, memory, sizeof(memory), NULL, 0);
        add(t, 20, memory, sizeof(memory), NULL, 0);
    }
    add(t, 32, fields, 1, NULL, 0);
    add(t, 127, NULL, 0, NULL, 0);
}

static void
measure(const struct table *t)
{
    u8 before[sizeof(t->bytes)];
    memcpy(before, t->bytes, t->len);
    tables = t->bytes;
    tables_len = t->len;
    measured_len = hashes = events = fallbacks = 0;
    tpm_smbios_measure();
    assert(hashes == 1 && events == 1 && allocations == 0);
    assert(memcmp(before, t->bytes, t->len) == 0);
}

static void
expect(const struct table *t, const struct table *expected, u32 fallback)
{
    measure(t);
    assert(measured_len == expected->len);
    assert(memcmp(measured, expected->bytes, expected->len) == 0);
    assert(fallbacks == fallback);
}

static void
expect_normalized(const struct table *t, const struct table *expected)
{
    expect(t, CONFIG_TCGBIOS_NORMALIZED_SMBIOS ? expected : t, 0);
}

static void
expect_raw(const struct table *t)
{
    expect(t, t, CONFIG_TCGBIOS_NORMALIZED_SMBIOS ? 1 : 0);
}

static void
check_type_1_strings(u8 serial_index, const char *const *strings, u32 count,
                     const char *const *normalized)
{
    struct table t = {0}, expected = {0};
    add_type_1(&t, serial_index, 0x11, strings, count);
    add(&t, 127, NULL, 0, NULL, 0);
    add_type_1(&expected, serial_index, 0, normalized, count);
    add(&expected, 127, NULL, 0, NULL, 0);
    expect_normalized(&t, &expected);
}

int
main(void)
{
    const struct machine golden = {"1.16.3-v1", "SN-0001", "model-a", 0x11, 4, 2};
    const struct machine clone = {"1.16.3-v1", "SN-0002", "model-a", 0x22, 2, 3};
    struct table t, expected, other;

    build(&t, &golden, 0);
    build(&expected, &golden, 1);
    expect_normalized(&t, &expected);
    build(&other, &clone, 0);
    expect_normalized(&other, &expected);

    // Only the serial, UUID, CPUs and memory are normalized.
    struct machine changed = golden;
    changed.sku = "model-b";
    build(&other, &changed, 1);
    assert(other.len != expected.len || memcmp(other.bytes, expected.bytes, other.len));
    build(&t, &changed, 0);
    expect_normalized(&t, &other);
    changed = golden;
    changed.bios_version = "1.16.3-v2";
    build(&other, &changed, 1);
    assert(other.len != expected.len || memcmp(other.bytes, expected.bytes, other.len));
    build(&t, &changed, 0);
    expect_normalized(&t, &other);

    const char *strings[] = {"Example", "Product", "SN-0001", "model-a"};
    const char *no_serial[] = {"Example", "Product", "-", "model-a"};
    check_type_1_strings(3, strings, 4, no_serial);
    check_type_1_strings(0, strings, 4, strings);
    check_type_1_strings(9, strings, 4, strings);
    check_type_1_strings(3, NULL, 0, NULL);

    // A serial number string that another field shares is measured unchanged.
    struct table shared = {0};
    add_type_1(&shared, 4, 0x11, strings, 4);
    add(&shared, 127, NULL, 0, NULL, 0);
    expect_raw(&shared);

    // So is a string set that starts with an empty string.
    const char *empty_first[] = {"", "Example", "SN-0001"};
    struct table empty = {0};
    add_type_1(&empty, 3, 0x11, empty_first, 3);
    add(&empty, 127, NULL, 0, NULL, 0);
    expect_raw(&empty);

    // So is a type 1 structure with a partial UUID.
    const u8 partial_uuid[] = {1, 2, 0, 3, 0x11, 0x11, 0x11, 0x11};
    struct table partial = {0};
    add(&partial, 1, partial_uuid, sizeof(partial_uuid), strings, 3);
    add(&partial, 127, NULL, 0, NULL, 0);
    expect_raw(&partial);

    // Bytes after the end-of-table structure are still measured.
    build(&t, &golden, 0);
    build(&expected, &golden, 1);
    memcpy(&t.bytes[t.len], "\x7f\x04\x00\x00", 4);
    memcpy(&expected.bytes[expected.len], "\x7f\x04\x00\x00", 4);
    t.len += 4;
    expected.len += 4;
    expect_normalized(&t, &expected);

    // A table that does not parse, or no copy, is measured unchanged.
    build(&t, &golden, 0);
    t.len -= 1;
    expect_raw(&t);
    build(&t, &golden, 0);
    t.bytes[t.len - 5] = 2;
    expect_raw(&t);
    build(&t, &golden, 0);
    t.bytes[t.len - 5] = 5;
    expect_raw(&t);
    build(&t, &golden, 0);
    allocation_fails = 1;
    expect_raw(&t);
    allocation_fails = 0;

    printf("PASS: SMBIOS measurement with CONFIG_TCGBIOS_NORMALIZED_SMBIOS=%d\n",
           CONFIG_TCGBIOS_NORMALIZED_SMBIOS);
    return 0;
}
