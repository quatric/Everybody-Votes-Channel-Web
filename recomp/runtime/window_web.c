// The game's window in a browser, in place of window.c. There is no GLFW here: the page
// owns the canvas and passes keys and the pointer in through the web_* calls below (the
// shell's script calls them; Emscripten forwards them to the thread main() runs on).
// The WebGL context is made by the graphics thread (gx_gl.c), which is the only one to
// draw. This thread only waits and polls controllers, as window_run does elsewhere.
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h> // For the key numbers controllers.c names keys by; the page sends the same ones.
#include <emscripten.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "console.h"
#include "controllers.h"
#include "gx_backend.h"
#include "hardware.h"
#include "input.h"
#include "ios.h"
#include "pads.h"

enum { POWER_OFF_SECONDS = 5, WINDOW_HEIGHT = 720 };
static int frame_width, frame_height;
static volatile int stopping;

static const uint32_t control_buttons[KEY_CONTROLS] = {
    [KEY_UP] = BUTTON_UP,       [KEY_DOWN] = BUTTON_DOWN,     [KEY_LEFT] = BUTTON_LEFT,     [KEY_RIGHT] = BUTTON_RIGHT,
    [KEY_A] = BUTTON_A,         [KEY_B] = BUTTON_B,           [KEY_ONE] = BUTTON_ONE,       [KEY_TWO] = BUTTON_TWO,
    [KEY_PLUS] = BUTTON_PLUS,   [KEY_MINUS] = BUTTON_MINUS,   [KEY_HOME] = BUTTON_HOME,     [KEY_L] = BUTTON_CLASSIC_L,
    [KEY_R] = BUTTON_CLASSIC_R, [KEY_ZL] = BUTTON_CLASSIC_ZL, [KEY_ZR] = BUTTON_CLASSIC_ZR, [KEY_C] = BUTTON_NUNCHUK_C,
    [KEY_Z] = BUTTON_NUNCHUK_Z,
};

// `key` is a GLFW key number; the page turns each key's code into one.
EMSCRIPTEN_KEEPALIVE void web_key(int key, int down)
{
    int player = controllers_keyboard_player();
    KeyControl controls[KEY_CONTROLS];
    int count = controllers_controls_for(key, controls, KEY_CONTROLS);
    static int stick[4];
    for (int i = 0; i < count; i++) {
        KeyControl control = controls[i];
        if (control_buttons[control] && player >= 0) input_hold(player, control_buttons[control], down);
        if (control >= KEY_STICK_UP && control <= KEY_STICK_RIGHT && player >= 0) {
            stick[control - KEY_STICK_UP] = down;
            float x = (float)(stick[KEY_STICK_RIGHT - KEY_STICK_UP] - stick[KEY_STICK_LEFT - KEY_STICK_UP]);
            float y = (float)(stick[0] - stick[KEY_STICK_DOWN - KEY_STICK_UP]);
            input_stick(player, x, y);
            input_nunchuk_stick(player, x, y);
        }
        if (control == KEY_SHAKE && down && player >= 0) input_shake(player);
    }
}

// The pointer, from -1 to 1 across the picture, and the two mouse buttons (0 left, 1 right).
EMSCRIPTEN_KEEPALIVE void web_pointer(float x, float y)
{
    int player = controllers_mouse_player();
    if (player >= 0 && controllers_player(player)->pointer & POINTER_MOUSE) input_pointer(player, x, y);
}

EMSCRIPTEN_KEEPALIVE void web_button(int button, int down)
{
    int player = controllers_mouse_player();
    if (player >= 0 && button == 0) input_hold(player, BUTTON_A, down);
    if (player >= 0 && button == 1) input_hold(player, BUTTON_B, down);
}

// The canvas's size in pixels, which the picture is stretched to.
EMSCRIPTEN_KEEPALIVE void web_size(int width, int height)
{
    frame_width = width;
    frame_height = height;
}

EMSCRIPTEN_KEEPALIVE void web_stop(void)
{
    stopping = 1;
}

void window_create(void)
{
    gx_backend_choose();
    gx_backend->window_prepare();
    // The console's own setting says whether the TV is widescreen (IPL.AR), as in window.c.
    uint8_t widescreen = 0;
    files_system_setting("IPL.AR", &widescreen, 1);
    frame_height = WINDOW_HEIGHT;
    frame_width = widescreen ? WINDOW_HEIGHT * 16 / 9 : WINDOW_HEIGHT * 4 / 3;
    gx_backend->window_ready(0);
}

struct GLFWwindow *window_handle(void)
{
    return 0;
}
void window_refresh_size(void) {}
void window_size(int *width, int *height)
{
    *width = frame_width;
    *height = frame_height;
}

void window_run(void)
{
    while (!stopping) {
        pads_poll();
        usleep((useconds_t)(pads_wait_seconds() * 1e6)); // Services what the page sends in, as a sleeping pthread does.
    }
    fprintf(stderr, "console: the page asked to stop\n");
    if (power_button_press()) {
        fprintf(stderr, "console: the power button is pressed\n");
        for (int i = 0; i < POWER_OFF_SECONDS * 20; i++) {
            pads_poll();
            usleep(50000);
        }
        fprintf(stderr, "console: the program didn't turn off within %d seconds\n", POWER_OFF_SECONDS);
    }
    console_power_off("off");
}
