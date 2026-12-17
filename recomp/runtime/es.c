// /dev/es, the title system: which titles are installed, their metadata and tickets,
// their contents, and who the running program is. Each request is one table entry,
// checked for its number of inputs and outputs before it runs.
#include <stdio.h>
#include <string.h>

#include "console.h"
#include "cpu.h"
#include "drive.h"
#include "gaps.h"
#include "es.h"
#include "title.h"
#include "ios.h"
#include "titles.h"

#define MENU_TITLE     0x0000000100000002ull
// The Wii Menu starts a GameCube disc by launching BC, with LAUNCH_BC or LAUNCH_TITLE,
// which starts MIOS, which puts the Wii in GameCube mode and boots the disc.
#define BC_TITLE       0x0000000100000100ull
#define MIOS_TITLE     0x0000000100000101ull
#define TMD_IOS_OFFSET 0x184

enum {
    LAUNCH_TITLE = 0x08,
    DI_GET_TICKET_VIEW = 0x1b,
    LAUNCH_BC = 0x25,
    GET_TITLE_DIR = 0x1d,
    GET_TITLE_ID = 0x20,
    CHECK_KOREA_REGION = 0x45,
    TITLE_ID_BYTES = 8,
    TITLE_DIR_BYTES = 30
};

uint64_t es_read_title(uint32_t address)
{
    return (uint64_t)rd32(address) << 32 | rd32(address + 4);
}

void es_write_title(uint32_t address, uint64_t title)
{
    wr32(address, (uint32_t)(title >> 32));
    wr32(address + 4, (uint32_t)title);
}

// Where a title keeps its saves.
static int get_title_dir(const IosVectors *vectors)
{
    uint32_t title = ios_in_sized(vectors, 0, TITLE_ID_BYTES), out = ios_out_sized(vectors, 0, TITLE_DIR_BYTES);
    if (!title || !out) return ES_EINVAL;
    uint64_t id = es_read_title(title);
    snprintf((char *)host(out), TITLE_DIR_BYTES, "/title/%08x/%08x/data", (uint32_t)(id >> 32), (uint32_t)id);
    return 0;
}

// The running program's own title.
static int get_title_id(const IosVectors *vectors)
{
    uint32_t out = ios_out_sized(vectors, 0, TITLE_ID_BYTES);
    if (!out) return ES_EINVAL;
    es_write_title(out, (uint64_t)title->title_high << 32 | title->title_low);
    return 0;
}

// The ticket of the disc that's in, or of the one passed in.
static int di_get_ticket_view(const IosVectors *vectors)
{
    static uint8_t ticket[TICKET_BYTES];
    uint32_t out = ios_out_sized(vectors, 0, TICKET_VIEW_BYTES), given = ios_in_sized(vectors, 0, TICKET_BYTES);
    if (!out) return ES_EINVAL;
    if (given)
        memcpy(ticket, host(given), TICKET_BYTES);
    else if (drive_ticket(ticket, TICKET_BYTES) != TICKET_BYTES)
        return ES_EINVAL;
    ticket_view(ticket, host(out));
    return 0;
}

// The IOS the disc in the drive asks for, from its TMD, or 0.
static uint64_t disc_ios(void)
{
    uint8_t tmd[TMD_IOS_OFFSET + 8];
    if (drive_tmd(tmd, sizeof tmd) != sizeof tmd) return 0;
    uint64_t id = 0;
    for (int i = 0; i < 8; i++)
        id = id << 8 | tmd[TMD_IOS_OFFSET + i];
    return id;
}

// Starting another title. The console starts afresh with it, as a real Wii does. The
// Wii Menu starts a disc by loading it, then reloading the IOS its TMD asks for, then
// jumping in: the reload is where the console hands over to the disc. Games go back to
// the Wii Menu by launching it, and the menu starts channels the same way. A title
// that isn't installed with native code can't run, so it's refused, and reported.
// Without a console, a title started on its own has nothing to go to. For a GameCube
// disc the menu launches BC, and the console starts the disc in its GameCube mode, as
// Dolphin does, rather than running BC and MIOS themselves.
static int launch(uint64_t id)
{
    fprintf(stderr, "es: launch %08x-%08x\n", (uint32_t)(id >> 32), (uint32_t)id);
    if (!console_running()) return ES_EINVAL;
    uint64_t running = (uint64_t)title->title_high << 32 | title->title_low;
    if (id == MENU_TITLE || console_has_title(id)) console_restart(id);
    if (running == MENU_TITLE && drive_has_disc() && id == disc_ios()) console_restart(CONSOLE_DISC);
    int gamecube_mode = id == BC_TITLE || id == MIOS_TITLE;
    if (running == MENU_TITLE && gamecube_mode && drive_is_gamecube()) console_restart(CONSOLE_DISC);
    gap_hit(gamecube_mode ? "ios.mios_gamecube_mode" : "ios.launch_untranslated_title", (uint32_t)id);
    return ES_EINVAL;
}

static int launch_title(const IosVectors *vectors)
{
    uint32_t in = ios_in_sized(vectors, 0, TITLE_ID_BYTES);
    return in ? launch(es_read_title(in)) : ES_EINVAL;
}

// BC by its own request, as Dolphin's ES has it.
static int launch_bc(const IosVectors *vectors)
{
    (void)vectors;
    return launch(BC_TITLE);
}

// Whether this is a Korean console. The menu asks, to spot one changed to another region.
static int check_korea_region(const IosVectors *vectors)
{
    return ES_EINVAL;
}

static const EsRequest requests[] = {
    {LAUNCH_TITLE, 2, 0, launch_title},
    {LAUNCH_BC, 0, 0, launch_bc},
    {GET_TITLE_DIR, 1, 1, get_title_dir},
    {GET_TITLE_ID, 0, 1, get_title_id},
    {DI_GET_TICKET_VIEW, 1, 1, di_get_ticket_view},
    {CHECK_KOREA_REGION, 0, 0, check_korea_region},
    {0, 0, 0, 0},
};

static const EsRequest *find(const EsRequest *table, uint32_t code)
{
    for (; table->run; table++)
        if (table->code == code) return table;
    return 0;
}

int es_request(uint32_t command, uint32_t request)
{
    if (command != IOS_IOCTLV) return IOS_UNHANDLED;
    uint32_t code = rd32(request + 12);
    IosVectors vectors = ios_vectors(request);
    const EsRequest *found = find(requests, code);
    if (!found) found = find(es_title_requests, code);
    if (!found) found = find(es_content_requests, code);
    if (found) {
        if (vectors.inputs != found->inputs || vectors.outputs != found->outputs) {
            fprintf(stderr, "es: request %x came with %u inputs and %u outputs\n", code, vectors.inputs,
                    vectors.outputs);
            return ES_EINVAL;
        }
        int result = found->run(&vectors);
        // With the full trace, the title each request names in its first input, if any.
        uint32_t named = vectors.inputs ? ios_in_sized(&vectors, 0, TITLE_ID_BYTES) : 0;
        if (named && ios_trace_all()) {
            uint32_t word = vectors.outputs ? ios_out_sized(&vectors, 0, 4) : 0;
            fprintf(stderr, "es: %x for %016llx -> %d, first word out %08x\n", code,
                    (unsigned long long)es_read_title(named), result, word ? rd32(word) : 0);
        }
        return result;
    }
    return IOS_UNHANDLED;
}
