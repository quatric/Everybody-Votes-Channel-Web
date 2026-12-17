// Guest threads on the web (the WebAssembly branch of threads.c): contexts saved and loaded
// across Asyncify fibers the way the game's scheduler does it. Built with emcc, run in Node.
#include <emscripten.h>

#include "harness.h"

uint8_t guest_window[1u << 28] __attribute__((aligned(65536)));
uint32_t hw_read(uint32_t address, int bytes)
{
    (void)address;
    (void)bytes;
    return 0;
}
void hw_write(uint32_t address, uint32_t value, int bytes)
{
    (void)address;
    (void)value;
    (void)bytes;
}
void interrupts_turned_on_soon(void) {}

enum { THREADS = 3, ROUNDS = 5000, ENTRY = 0x80001000u, HANDLER = 0x80003000u, STACKS = 0x80200000u };
static uint32_t context(int i)
{
    return 0x80100000u + i * 0x800u;
} // THREADS is the program's own.
static int counts[THREADS], exceptions, wrong_registers;

// What the translated scheduler does: save this context, and when that is the first return,
// load another one.
static void switch_context(uint32_t from, uint32_t to)
{
    cpu.r[3] = from;
    cpu.lr = 0x80002000u;
    SAVE_CONTEXT_CALL(save_context());
    if (cpu.r[3]) return; // Something loaded this context again.
    cpu.r[3] = to;
    load_context();
}

static void thread(void)
{
    int id = (int)cpu.r[14]; // Each context starts with its number in r14.
    for (int i = 0; i < ROUNDS; i++) {
        counts[id]++;
        cpu.r[14] = (uint32_t)id;
        cpu.r[1] = STACKS + id * 0x1000u;
        if (id == 1 && i % 1000 == 7) { // An exception taken on this thread's own stack.
            wr32(0x800000d4, context(10 + id));
            enter_exception(8, HANDLER);
        }
        switch_context(context(id), context((id + 1) % THREADS));
        if (cpu.r[14] != (uint32_t)id || cpu.r[1] != STACKS + id * 0x1000u) wrong_registers++;
    }
    cpu.r[3] = context(THREADS); // The first to finish wakes the program.
    load_context();
}

void dispatch(uint32_t address)
{
    if (address == ENTRY) {
        thread();
    } else if (address == HANDLER) {
        exceptions++;
        cpu.r[3] = cpu.r[4]; // The handler loads the context the exception saved.
        load_context();
    } else {
        printf("FAILED dispatch to %08x\n", address);
        exit(1);
    }
}

int main(void)
{
    memory_start();
    for (int i = 0; i < THREADS; i++) { // As OSCreateThread leaves them: not yet run.
        wr32(context(i) + 0x198, ENTRY);
        wr32(context(i) + 14 * 4, (uint32_t)i);
    }
    double start = emscripten_get_now();
    switch_context(context(THREADS), context(0)); // Comes back when the first thread finishes.
    double ms = emscripten_get_now() - start;
    for (int i = 0; i < THREADS; i++)
        CHECK_EQ(counts[i], ROUNDS);
    CHECK_EQ(wrong_registers, 0);
    CHECK_EQ(exceptions, ROUNDS / 1000);
    printf("%d switches, %.2f us each\n", THREADS * ROUNDS, ms * 1000.0 / (THREADS * ROUNDS));
    return finish();
}
