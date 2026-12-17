// WiiConnect24's user ID, the "Wii Number". A Wii makes it offline on first use from
// its console number, region and model, and keeps it in nwc24msg.cfg. The algorithm
// and the file layout follow Dolphin's NetKDRequest.cpp and NWC24Config (GPL-2.0+).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ios.h"

enum {
    CONFIG_BYTES = 0x400,
    CONFIG_ID = 8,
    CONFIG_GENERATION = 0x10,
    CONFIG_STAGE = 0x14,
    CONFIG_CHECKSUM = 0x3fc,
    STAGE_INITIAL = 0,
    STAGE_GENERATED = 1,
    STAGE_REGISTERED = 2,
    WC24_OK = 0,
    WC24_FATAL = -1,
    WC24_FILE = -16,
    WC24_ID_GENERATED = -35,
    WC24_ID_REGISTERED = -36,
    SETTINGS_BYTES = 0x100,
    MAX_PATH = 1024,
};

#define CONFIG_PATH   "/shared2/wc24/nwc24msg.cfg"
#define BACKUP_PATH   "/shared2/wc24/nwc24msg.cbk"
#define SETTINGS_PATH "/title/00000001/00000002/data/setting.txt"

static uint32_t get32(const uint8_t *data)
{
    return (uint32_t)data[0] << 24 | data[1] << 16 | data[2] << 8 | data[3];
}
static void put32(uint8_t *data, uint32_t value)
{
    for (int i = 0; i < 4; i++)
        data[i] = (uint8_t)(value >> (24 - 8 * i));
}

static int read_file(const char *path, uint8_t *out, size_t bytes)
{
    char full[MAX_PATH];
    if (!files_find(path, full, sizeof full)) return 0;
    FILE *file = fopen(full, "rb");
    size_t got = file ? fread(out, 1, bytes, file) : 0;
    if (file) fclose(file);
    return got == bytes;
}

static int write_file(const char *path, const uint8_t *data, size_t bytes)
{
    char full[MAX_PATH];
    files_save_path(path, full, sizeof full);
    files_make_parents(full);
    return files_write_whole(full, data, bytes); // A cut-off write never replaces the old file.
}

// A value such as AREA, MODEL or GAME from setting.txt, which is lightly scrambled.
int console_setting(const char *name, char *out, size_t limit)
{
    uint8_t data[SETTINGS_BYTES + 1] = {0};
    if (!read_file(SETTINGS_PATH, data, SETTINGS_BYTES)) return 0;
    uint32_t key = 0x73b5dbfa;
    for (int i = 0; i < SETTINGS_BYTES; i++) {
        data[i] ^= (uint8_t)key;
        key = key >> 31 | key << 1;
    }
    char wanted[32];
    snprintf(wanted, sizeof wanted, "%s=", name);
    for (char *line = (char *)data; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : 0) {
        if (strncmp(line, wanted, strlen(wanted))) continue;
        size_t length = strcspn(line + strlen(wanted), "\r\n");
        if (length >= limit) return 0;
        memcpy(out, line + strlen(wanted), length);
        out[length] = 0;
        return 1;
    }
    return 0;
}

// setting.txt's scrambling: each byte against a key that turns one bit a byte. The same
// step undoes it.
static void scramble_settings(uint8_t *data)
{
    uint32_t key = 0x73b5dbfa;
    for (int i = 0; i < SETTINGS_BYTES; i++) {
        data[i] ^= (uint8_t)key;
        key = key >> 31 | key << 1;
    }
}

// A console of the disc's own region, as Dolphin's boot makes setting.txt for it
// (Boot_BS2Emu.cpp, SetupWiiMemory): games check AREA, GAME and VIDEO against the disc,
// and Mario Party 9 stops with "Region Error!" when the file isn't there. A Wii storage
// folder with its own copy keeps it; otherwise the save folder's copy is written for each
// disc, so a console started with a US disc after a European one becomes a US console.
void console_settings_make(char region)
{
    // WII_RECOMP_LOCATION=<country>,<region>,<latitude>,<longitude> is where the console is set to, as the Wii's
    // region setting holds it (IPL.SADR): a country code (49 is the United States), a region in it (a state), and
    // two 16-bit coordinates, each the degrees divided by 360/65536. A channel that asks for the region (Everybody
    // Votes) reads this; without it a console has none.
    unsigned country, place, latitude, longitude;
    const char *location = getenv("WII_RECOMP_LOCATION");
    if (location && sscanf(location, "%u,%u,%u,%u", &country, &place, &latitude, &longitude) == 4 && country &&
        country < 256 && place < 256) {
        enum { SADR_COORDINATES = 0x1004 };
        const uint8_t start[2] = {(uint8_t)country, (uint8_t)place};
        const uint8_t end[4] = {(uint8_t)(latitude >> 8), (uint8_t)latitude, (uint8_t)(longitude >> 8),
                                (uint8_t)longitude};
        files_system_setting_patch("IPL.SADR", 0, start, sizeof start);
        files_system_setting_patch("IPL.SADR", SADR_COORDINATES, end, sizeof end);
    }
    static const struct {
        char letters[12];
        const char *area, *video, *game, *code, *model;
    } regions[] = {
        {"EN", "USA", "NTSC", "US", "LU", "RVL-001(USA)"},
        {"JW", "JPN", "NTSC", "JP", "LJ", "RVL-001(JPN)"},
        {"KQT", "KOR", "NTSC", "KR", "LKH", "RVL-001(KOR)"},
        {"", "EUR", "PAL", "EU", "LEH", "RVL-001(EUR)"}, // Every other letter: the PAL countries.
    };
    char storage[MAX_PATH];
    FILE *own = files_storage_path(SETTINGS_PATH, storage, sizeof storage) ? fopen(storage, "rb") : 0;
    if (own) {
        fclose(own);
        return;
    }
    size_t chosen = 3;
    for (size_t i = 0; i < 3; i++)
        if (region && strchr(regions[i].letters, region)) chosen = i;
    // Only a European console has the 60 Hz choice (IPL.E60); a game from elsewhere that
    // finds it on asks for EuRGB60, which its VIConfigure then refuses (Mario Strikers Charged).
    files_system_setting_set("IPL.E60", chosen == 3);
    uint8_t data[SETTINGS_BYTES] = {0};
    snprintf((char *)data, sizeof data,
             "AREA=%s\r\nMODEL=%s\r\nDVD=0\r\nMPCH=0x7FFE\r\nCODE=%s\r\nSERNO=000000000\r\nVIDEO=%s\r\nGAME=%s\r\n",
             regions[chosen].area, regions[chosen].model, regions[chosen].code, regions[chosen].video,
             regions[chosen].game);
    scramble_settings(data);
    uint8_t before[SETTINGS_BYTES];
    if (read_file(SETTINGS_PATH, before, SETTINGS_BYTES) && !memcmp(before, data, SETTINGS_BYTES)) return;
    if (write_file(SETTINGS_PATH, data, SETTINGS_BYTES))
        fprintf(stderr, "storage: setting.txt made for a %s console\n", regions[chosen].area);
}

// The file as the system menu leaves it in memory at 0x80003800, still scrambled.
int console_settings_raw(uint8_t *out)
{
    return read_file(SETTINGS_PATH, out, SETTINGS_BYTES);
}

static uint8_t area_code(const char *area)
{
    static const struct {
        const char *name;
        uint8_t code;
    } areas[] = {
        {"JPN", 0}, {"USA", 1}, {"EUR", 2}, {"AUS", 2}, {"BRA", 1}, {"TWN", 3}, {"ROC", 3},
        {"KOR", 4}, {"HKG", 5}, {"ASI", 5}, {"LTN", 1}, {"SAF", 2}, {"CHN", 6},
    };
    for (size_t i = 0; i < sizeof areas / sizeof areas[0]; i++)
        if (!strcmp(area, areas[i].name)) return areas[i].code;
    return 7;
}

static uint8_t hardware_model(const char *model)
{
    if (!strncmp(model, "RVL", 3)) return 1;
    if (!strncmp(model, "RVD", 3)) return 2;
    if (!strncmp(model, "RVT", 3) || !strncmp(model, "RVV", 3)) return 0;
    return 7;
}

static int make_user_id(uint64_t *id, uint32_t console, uint16_t counter, uint8_t model, uint8_t area)
{
    static const uint8_t positions[8] = {1, 5, 0, 4, 2, 3, 6, 7};
    static const uint8_t nibbles[16] = {4, 11, 7, 9, 15, 1, 13, 3, 12, 2, 6, 14, 8, 0, 10, 5};
    uint64_t mix = (uint64_t)area << 50 | (uint64_t)model << 47 | (uint64_t)console << 15 | (uint64_t)counter << 10;
    const uint64_t original = mix;
    for (int bit = 0; bit <= 42; bit++) {
        if ((mix >> (52 - bit)) & 1) mix ^= 0x635ull << (42 - bit);
    }
    mix = (original | (mix & 0xffffffffull)) ^ 0x0000b3b3b3b3b3b3ull;
    mix = mix >> 10 | (mix & 0x3ff) << (11 + 32);
    for (int i = 0; i <= 5; i++) {
        uint8_t byte = (uint8_t)(mix >> (i * 8));
        byte = (uint8_t)(nibbles[byte >> 4] << 4 | nibbles[byte & 15]);
        mix = (mix & ~(0xffull << (i * 8))) | (uint64_t)byte << (i * 8);
    }
    const uint64_t shuffled = mix;
    for (int i = 0; i <= 5; i++) {
        uint8_t byte = (uint8_t)(shuffled >> (i * 8));
        mix = (mix & ~(0xffull << (positions[i] * 8))) | (uint64_t)byte << (positions[i] * 8);
    }
    mix &= 0x001fffffffffffffull;
    mix = mix << 1 | ((mix >> 52) & 1);
    mix ^= 0x00005e5e5e5e5e5eull;
    mix &= 0x001fffffffffffffull;
    *id = mix;
    return mix > 9999999999999999ull ? WC24_FATAL : WC24_OK;
}

void wc24_request_user_id(uint8_t *out);

// A console whose number was chosen (WII_RECOMP_WII_NUMBER) already has it, as one that has been through its
// first start does: WiiConnect24's check finds no number in a config that has none and a channel that uses
// it (Everybody Votes) reports it can't connect. A console without a chosen number still waits to be asked.
void wc24_first_start(void)
{
    uint8_t out[16];
    if (getenv("WII_RECOMP_WII_NUMBER")) wc24_request_user_id(out);
}

// Makes the ID if there isn't one yet. Writes a result word, the ID and the stage to `out`.
void wc24_request_user_id(uint8_t *out)
{
    uint8_t config[CONFIG_BYTES];
    int32_t result;
    if (!read_file(CONFIG_PATH, config, sizeof config)) {
        memset(out, 0, 16);
        put32(out, (uint32_t)WC24_FILE);
        return;
    }
    uint32_t stage = get32(config + CONFIG_STAGE);
    if (stage == STAGE_INITIAL) {
        char area[16], model[16];
        if (console_setting("AREA", area, sizeof area) && console_setting("MODEL", model, sizeof model)) {
            uint64_t id;
            uint32_t generation = get32(config + CONFIG_GENERATION), console = IOS_DEVICE_ID;
            uint8_t kind = hardware_model(model);
            // WII_RECOMP_WII_NUMBER=<console number in hex>,<counter 0-31>,<model 0-7> makes this console's number its
            // own instead of the one every console here shares (a browser gives each visitor one, with a model no real
            // Wii has).
            const char *chosen = getenv("WII_RECOMP_WII_NUMBER");
            unsigned own_console, own_counter, own_model;
            if (chosen && sscanf(chosen, "%x,%u,%u", &own_console, &own_counter, &own_model) == 3 && own_counter < 32 &&
                own_model < 8) {
                console = own_console, generation = own_counter, kind = (uint8_t)own_model;
            }
            result = make_user_id(&id, console, (uint16_t)generation, kind, area_code(area));
            put32(config + CONFIG_ID, (uint32_t)(id >> 32));
            put32(config + CONFIG_ID + 4, (uint32_t)id);
            // The library refuses a config whose counter is past 31, so the last generation stays 31.
            put32(config + CONFIG_GENERATION, generation < 31 ? generation + 1 : 31);
            put32(config + CONFIG_STAGE, STAGE_GENERATED);
            uint32_t sum = 0;
            for (int i = 0; i < CONFIG_CHECKSUM; i += 4)
                sum += get32(config + i);
            put32(config + CONFIG_CHECKSUM, sum);
            if (!write_file(CONFIG_PATH, config, sizeof config) || !write_file(BACKUP_PATH, config, sizeof config))
                result = WC24_FILE;
            fprintf(stderr, "wc24: made this console's user ID\n");
        } else {
            result = WC24_FATAL;
        }
    } else {
        result = stage == STAGE_GENERATED ? WC24_ID_GENERATED : WC24_ID_REGISTERED;
    }
    memset(out, 0, 16);
    put32(out, (uint32_t)result);
    memcpy(out + 4, config + CONFIG_ID, 8);
    memcpy(out + 12, config + CONFIG_STAGE, 4);
}
