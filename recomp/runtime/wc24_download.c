// WiiConnect24's downloads, as the system's KD service does them when a channel asks for a task
// "now" (ioctl 0x0E of /dev/net/kd/request). The task is in the download list
// (/shared2/wc24/nwc24dl.bin: a header, then 0x200 bytes a task from 0x800). Its URL is fetched,
// through the page (net_web.c), and the file goes into the channel's own archive, wc24dl.vff in
// its data folder: a small FAT disk (see system_files.c) that the channel then opens with its
// file library. A task with sub-tasks has a file for each one asked for, named "<file>.<NN>".
//
// The fetch takes as long as the network does, so the request is held and net_update asks
// wc24_download_poll about every millisecond until it is answered.
#ifdef __EMSCRIPTEN__
#define NET_WEB_NO_RENAME
#include "net_web.h"
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "cpu.h"
#include "ios.h"
#include "ios_vectors.h"
#include "net.h"

#define LIST_PATH "/shared2/wc24/nwc24dl.bin"
enum {
    LIST_TASKS_AT = 0x800,
    TASK_BYTES = 0x200,
    TASK_COUNT = 120,
    TASK_TYPE = 2,
    TASK_TITLE_HIGH = 12,
    TASK_TITLE_LOW = 16,
    TASK_SUB_TYPE = 0x25,
    TASK_SUB_MASK = 0x28,
    TASK_LAST_UPDATE = 0x30,
    TASK_LAST_SUB_UPDATE = 0x34,
    TASK_URL = 0xb4,
    TASK_URL_BYTES = 236,
    TASK_FILE = 0x1a0,
    TASK_FILE_BYTES = 64,
    TASK_UNUSED = 0xff,
    SUB_TASKS = 32,
    VFF_HEADER = 0x20,
    VFF_ROOT = 0x1000,
    CLUSTER = 512,
    ENTRY = 32,
    FAT12_MOST = 4084,
    ERROR_GENERAL = -1,
    WRAPPER = 0x140,
};

// ---- A FAT disk in a VFF: just enough to put a file in its top folder, or take one out.
typedef struct {
    uint8_t *image;
    long table, root, data; // Where the allocation table's two copies' size, the top folder and cluster 2 are.
    uint32_t clusters;      // How many there are, from 2.
    int fat12;
} Disk;

static uint32_t get16(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}
static void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static void put32(uint8_t *p, uint32_t v)
{
    put16(p, v);
    put16(p + 2, v >> 16);
}

static int disk_open(Disk *d, uint8_t *image, long size)
{
    if (size < 0x2000 || memcmp(image, "VFF ", 4)) return 0;
    uint32_t bytes = (uint32_t)image[8] << 24 | (uint32_t)image[9] << 16 | (uint32_t)image[10] << 8 | image[11];
    if ((long)bytes != size) return 0;
    d->image = image;
    d->table = (size / CLUSTER * 2 + CLUSTER - 1) / CLUSTER * CLUSTER; // 2 bytes a cluster, whole sectors.
    d->root = VFF_HEADER + 2 * d->table;
    d->data = d->root + VFF_ROOT;
    if (d->data >= size) return 0;
    d->clusters = (uint32_t)((size - d->data) / CLUSTER);
    d->fat12 = d->clusters <= FAT12_MOST;
    return memcmp(image + VFF_HEADER, image + VFF_HEADER + d->table, 4) == 0;
}
static uint32_t fat_get(const Disk *d, uint32_t c)
{
    const uint8_t *t = d->image + VFF_HEADER;
    if (!d->fat12) return get16(t + 2 * c);
    uint32_t at = c * 3 / 2, v = get16(t + at);
    return c & 1 ? v >> 4 : v & 0xfff;
}
static void fat_set(const Disk *d, uint32_t c, uint32_t value)
{
    for (int copy = 0; copy < 2; copy++) {
        uint8_t *t = d->image + VFF_HEADER + copy * d->table;
        if (!d->fat12) {
            put16(t + 2 * c, value);
            continue;
        }
        uint32_t at = c * 3 / 2, v = get16(t + at);
        v = c & 1 ? (v & 0x000f) | (value << 4) : (v & 0xf000) | (value & 0xfff);
        put16(t + at, v);
    }
}
static int is_end(const Disk *d, uint32_t v)
{
    return v >= (d->fat12 ? 0xff8u : 0xfff8u);
}
static void free_chain(const Disk *d, uint32_t c)
{
    for (int guard = 0; c >= 2 && c < d->clusters + 2 && guard < 1 << 16; guard++) {
        uint32_t next = fat_get(d, c);
        fat_set(d, c, 0);
        if (is_end(d, next) || !next) break;
        c = next;
    }
}

static uint8_t short_checksum(const uint8_t *name)
{
    uint8_t sum = 0;
    for (int i = 0; i < 11; i++)
        sum = (uint8_t)(((sum & 1) << 7) + (sum >> 1) + name[i]);
    return sum;
}
// The 8.3 name, and whether it says the whole name (else a long name goes with it).
static int make_short(const char *name, uint8_t out[11])
{
    memset(out, ' ', 11);
    const char *dot = strrchr(name, '.');
    size_t base = dot ? (size_t)(dot - name) : strlen(name), ext = dot ? strlen(dot + 1) : 0;
    int exact = base >= 1 && base <= 8 && ext <= 3, o = 0;
    for (size_t i = 0; i < base; i++) {
        char c = name[i];
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 32), exact = 0;
        else if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            c = '_', exact = 0;
        if (o < (exact || base <= 8 ? 8 : 6)) out[o++] = (uint8_t)c;
    }
    if (base > 8) {
        out[6] = '~';
        out[7] = '1';
    }
    for (size_t i = 0; i < ext && i < 3; i++) {
        char c = dot[1 + i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 32), exact = 0;
        out[8 + i] = (uint8_t)c;
    }
    return exact;
}
// The root folder's entry for a short name, or -1.
static int find_entry(const Disk *d, const uint8_t name[11])
{
    for (int i = 0; i < VFF_ROOT / ENTRY; i++) {
        const uint8_t *e = d->image + d->root + i * ENTRY;
        if (!e[0]) break;
        if (e[0] != 0xe5 && e[11] != 0x0f && !(e[11] & 0x18) && !memcmp(e, name, 11)) return i;
    }
    return -1;
}
static void remove_entry(const Disk *d, int at)
{
    uint8_t *e = d->image + d->root + at * ENTRY;
    free_chain(d, get16(e + 26));
    e[0] = 0xe5;
    while (at > 0 && (e - ENTRY)[11] == 0x0f && (e - ENTRY)[0] != 0xe5)
        e -= ENTRY, e[0] = 0xe5, at--;
}

// Puts a file in the top folder (replacing one of that name). 1 if it fits.
static int disk_put(const Disk *d, const char *name, const uint8_t *data, size_t length)
{
    size_t chars = strlen(name);
    if (!chars || chars > 63) return 0;
    uint8_t short_name[11];
    int exact = make_short(name, short_name);
    int old = find_entry(d, short_name);
    if (old >= 0) remove_entry(d, old);
    size_t parts = exact ? 0 : (chars + 12) / 13, need = parts + 1;
    // A run of free entries.
    int slot = -1;
    for (int i = 0, run = 0; i < VFF_ROOT / ENTRY && slot < 0; i++) {
        uint8_t first = d->image[d->root + i * ENTRY];
        run = (!first || first == 0xe5) ? run + 1 : 0;
        if ((size_t)run == need) slot = i - (int)need + 1;
    }
    if (slot < 0) return 0;
    // The clusters.
    uint32_t count = (uint32_t)((length + CLUSTER - 1) / CLUSTER), first = 0, last = 0, found = 0;
    for (uint32_t c = 2; c < d->clusters + 2 && found < count; c++) {
        if (fat_get(d, c)) continue;
        if (!found)
            first = c;
        else
            fat_set(d, last, c);
        last = c;
        found++;
        fat_set(d, c, d->fat12 ? 0xfff : 0xffff);
        memset(d->image + d->data + (long)(c - 2) * CLUSTER, 0, CLUSTER);
        size_t from = (size_t)(found - 1) * CLUSTER, bytes = length - from < CLUSTER ? length - from : CLUSTER;
        memcpy(d->image + d->data + (long)(c - 2) * CLUSTER, data + from, bytes);
    }
    if (found < count) { // Full: give back what was taken.
        if (first) free_chain(d, first);
        return 0;
    }
    // The entries, the long name's last part first.
    uint8_t sum = short_checksum(short_name);
    for (size_t p = 0; p < parts; p++) {
        uint8_t *e = d->image + d->root + (slot + (int)(parts - 1 - p)) * ENTRY;
        size_t part = p; // 0 is the first 13 characters.
        memset(e, 0xff, ENTRY);
        e[0] = (uint8_t)(part + 1) | (part == parts - 1 ? 0x40 : 0);
        e[11] = 0x0f, e[12] = 0, e[13] = sum, e[26] = e[27] = 0;
        static const uint8_t where[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
        for (int k = 0; k < 13; k++) {
            size_t at = part * 13 + (size_t)k;
            if (at > chars) break;
            put16(e + where[k], at == chars ? 0 : (uint8_t)name[at]);
        }
    }
    uint8_t *e = d->image + d->root + (slot + (int)parts) * ENTRY;
    memset(e, 0, ENTRY);
    memcpy(e, short_name, 11);
    e[11] = 0x20; // An archive file.
    put16(e + 16, 0x3c21), put16(e + 18, 0x3c21), put16(e + 24, 0x3c21);
    put16(e + 26, first);
    put32(e + 28, (uint32_t)length);
    return 1;
}

// ---- The task.
typedef struct {
    uint8_t record[TASK_BYTES];
    int found;
    uint16_t id;
    int index;
} Lookup;
static int lookup_task(uint8_t *data, long size, void *argument)
{
    Lookup *l = argument;
    l->found = 0;
    for (int i = 0; i < TASK_COUNT && LIST_TASKS_AT + (long)(i + 1) * TASK_BYTES <= size; i++) {
        const uint8_t *t = data + LIST_TASKS_AT + i * TASK_BYTES;
        if (t[TASK_TYPE] == TASK_UNUSED || ((uint32_t)t[0] << 8 | t[1]) != l->id) continue;
        memcpy(l->record, t, TASK_BYTES);
        l->found = 1, l->index = i;
        break;
    }
    return 0;
}
typedef struct {
    int index;
    uint32_t when;
    uint32_t sub_mask_done;
} Update;
static int update_task(uint8_t *data, long size, void *argument)
{
    Update *u = argument;
    if (LIST_TASKS_AT + (long)(u->index + 1) * TASK_BYTES > size) return 0;
    uint8_t *t = data + LIST_TASKS_AT + u->index * TASK_BYTES;
    for (int k = 0; k < 4; k++)
        t[TASK_LAST_UPDATE + k] = (uint8_t)(u->when >> (24 - 8 * k));
    for (int i = 0; i < SUB_TASKS; i++)
        if (u->sub_mask_done & (1u << i))
            for (int k = 0; k < 4; k++)
                t[TASK_LAST_SUB_UPDATE + 4 * i + k] = (uint8_t)(u->when >> (24 - 8 * k));
    return 1;
}
typedef struct {
    const char *name;
    const uint8_t *data;
    size_t length;
    int ok;
} Put;
static int put_file(uint8_t *data, long size, void *argument)
{
    Put *p = argument;
    Disk d;
    p->ok = disk_open(&d, data, size) && disk_put(&d, p->name, p->data, p->length);
    return p->ok;
}

// ---- The held request.
#ifdef __EMSCRIPTEN__
static struct {
    int running;
    uint32_t request, flags;
    Lookup task;
    uint32_t wanted, next, done_mask; // The sub-tasks (or file 0) still to fetch, the one to start, the ones got.
    int sub_tasks, fetch;             // A fetch's page slot, or -1.
    int result;
    char vff[96], host[128], path[256], name[96];
} job = {.fetch = -1};

static void finish(void)
{
    uint32_t out = rd32(job.request + 24) | 0x80000000u;
    wr32(out, (uint32_t)job.result);
    wr32(out + 8, 0);
    if (!job.result) {
        Update u = {job.task.index, (uint32_t)((time(0) - 946684800) / 60), job.done_mask};
        files_modify(LIST_PATH, update_task, &u);
    }
}
// Starts the next file; 0 when there is none left.
static int start_next(void)
{
    while (job.next < (job.sub_tasks ? SUB_TASKS : 1u) && !(job.wanted & (1u << job.next)))
        job.next++;
    if (job.next >= (job.sub_tasks ? SUB_TASKS : 1u)) return 0;
    const char *url = (const char *)job.task.record + TASK_URL, *file = (const char *)job.task.record + TASK_FILE;
    if (strncmp(url, "http://", 7)) return job.result = ERROR_GENERAL, 0;
    const char *slash = strchr(url + 7, '/');
    size_t host_length = slash ? (size_t)(slash - url - 7) : strlen(url + 7);
    snprintf(job.host, sizeof job.host, "%.*s", (int)host_length, url + 7);
    snprintf(job.path, sizeof job.path, "%s", slash ? slash : "/");
    // A sub-task's number goes into its address as the file's name does on the server: "<name>.<NN>".
    if (job.sub_tasks) {
        size_t at = strlen(job.path);
        snprintf(job.path + at, sizeof job.path - at, "%s%02u", strlen(job.path) && job.path[at - 1] == '/' ? "" : ".",
                 job.next);
    }
    snprintf(job.name, sizeof job.name, job.sub_tasks ? "%.60s.%02u" : "%.60s", file, job.next);
    fprintf(stderr, "wc24: downloading http://%s%s\n", job.host, job.path);
    job.fetch = web_fetch_begin(job.host, job.path);
    if (job.fetch < 0) return job.result = ERROR_GENERAL, 0;
    return 1;
}
int wc24_download_poll(uint32_t request)
{
    (void)request;
    if (job.fetch >= 0) {
        int status = 0;
        const uint8_t *body = 0;
        size_t length = 0;
        int state = web_fetch_poll(job.fetch, &status, &body, &length);
        if (!state) return IOS_NO_REPLY;
        if (state < 0 || status != 200) {
            fprintf(stderr, "wc24: %s failed (%d)\n", job.name, status);
            job.result = ERROR_GENERAL;
        } else if (length <= WRAPPER || !memcmp(body, "WC24", 4)) {
            // A WiiConnect24 file is signed: a 0x40 byte header and the signature (not checked here), then what the
            // channel gets. One whose header says WC24 is encrypted with a key of the title's own, which a browser
            // doesn't have.
            fprintf(stderr, "wc24: %s isn't a signed file (%zu bytes)\n", job.name, length);
            job.result = ERROR_GENERAL;
        } else {
            Put put = {job.name, body + WRAPPER, length - WRAPPER, 0};
            files_modify(job.vff, put_file, &put);
            if (!put.ok)
                fprintf(stderr, "wc24: no room in %s for %s (%zu bytes)\n", job.vff, job.name, length);
            else
                fprintf(stderr, "wc24: %s stored (%zu bytes)\n", job.name, length - WRAPPER);
            if (put.ok)
                job.done_mask |= 1u << job.next;
            else
                job.result = ERROR_GENERAL;
        }
        web_fetch_end(job.fetch);
        job.fetch = -1;
        job.next++;
    }
    if (!job.result && start_next()) return IOS_NO_REPLY;
    job.running = 0;
    finish();
    return 0;
}
int wc24_download_start(uint32_t request, uint32_t flags, uint32_t id, uint32_t mask)
{
    if (job.running) return -1;
    memset(&job.task, 0, sizeof job.task);
    job.task.id = (uint16_t)id;
    files_modify(LIST_PATH, lookup_task, &job.task);
    job.request = request, job.flags = flags, job.result = 0, job.next = 0, job.done_mask = 0, job.fetch = -1;
    if (!job.task.found) {
        fprintf(stderr, "wc24: no download task %u\n", id);
        job.result = ERROR_GENERAL;
        finish();
        return 0;
    }
    const uint8_t *t = job.task.record;
    job.sub_tasks = t[TASK_SUB_TYPE] != 0;
    uint32_t task_mask = (uint32_t)t[TASK_SUB_MASK] << 24 | (uint32_t)t[TASK_SUB_MASK + 1] << 16 |
                         (uint32_t)t[TASK_SUB_MASK + 2] << 8 | t[TASK_SUB_MASK + 3];
    job.wanted = job.sub_tasks ? (mask & task_mask) : 1;
    snprintf(job.vff, sizeof job.vff, "/title/%08x/%08x/data/wc24dl.vff",
             (unsigned)((uint32_t)t[TASK_TITLE_HIGH] << 24 | (uint32_t)t[TASK_TITLE_HIGH + 1] << 16 |
                        (uint32_t)t[TASK_TITLE_HIGH + 2] << 8 | t[TASK_TITLE_HIGH + 3]),
             (unsigned)((uint32_t)t[TASK_TITLE_LOW] << 24 | (uint32_t)t[TASK_TITLE_LOW + 1] << 16 |
                        (uint32_t)t[TASK_TITLE_LOW + 2] << 8 | t[TASK_TITLE_LOW + 3]));
    job.running = 1;
    if (!start_next()) {
        job.running = 0;
        finish();
        return 0;
    }
    net_hold(request, NET_KD_KIND, 0, 0);
    return IOS_NO_REPLY;
}
#else
// Without a page to fetch through, nothing is downloaded.
int wc24_download_start(uint32_t request, uint32_t flags, uint32_t id, uint32_t mask)
{
    (void)request, (void)flags, (void)id, (void)mask;
    return 0;
}
int wc24_download_poll(uint32_t request)
{
    (void)request;
    return 0;
}
#endif
