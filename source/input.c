#include "input.h"

#ifdef __SWITCH__
#include <string.h>
#include <switch.h>
#endif

#define REPEAT_DELAY_MS 300
#define REPEAT_RATE_MS  60
#define MAX_JOYSTICKS   8

// Thứ tự nút joystick của SDL2 bản Switch (theo bit HidNpadButton)
static const int joy_map[] = {
    [0]  = BTN_A,
    [1]  = BTN_B,
    [2]  = BTN_X,
    [3]  = BTN_Y,
    [4]  = -1,          // L stick click
    [5]  = -1,          // R stick click
    [6]  = BTN_L,
    [7]  = BTN_R,
    [8]  = BTN_L,       // ZL
    [9]  = BTN_R,       // ZR
    [10] = BTN_PLUS,
    [11] = BTN_MINUS,
    [12] = BTN_LEFT,
    [13] = BTN_UP,
    [14] = BTN_RIGHT,
    [15] = BTN_DOWN,
    [16] = BTN_LEFT,    // stick trái
    [17] = BTN_UP,
    [18] = BTN_RIGHT,
    [19] = BTN_DOWN,
};
#define JOY_MAP_LEN ((int)(sizeof(joy_map) / sizeof(joy_map[0])))

#ifndef __SWITCH__
static SDL_Joystick *joysticks[MAX_JOYSTICKS];
#endif

// Số nguồn (phím / nút joystick) đang giữ cho mỗi Button
static int sources_down[BTN_COUNT];
static bool held[BTN_COUNT];
static bool pressed[BTN_COUNT];
static Uint32 next_repeat[BTN_COUNT];

static int key_to_button(SDL_Keycode key) {
    switch (key) {
    case SDLK_UP:        return BTN_UP;
    case SDLK_DOWN:      return BTN_DOWN;
    case SDLK_LEFT:      return BTN_LEFT;
    case SDLK_RIGHT:     return BTN_RIGHT;
    case SDLK_RETURN:
    case SDLK_z:         return BTN_A;
    case SDLK_BACKSPACE:
    case SDLK_x:         return BTN_B;
    case SDLK_a:         return BTN_Y;
    case SDLK_s:         return BTN_X;
    case SDLK_q:         return BTN_L;
    case SDLK_w:         return BTN_R;
    case SDLK_ESCAPE:    return BTN_PLUS;
    case SDLK_TAB:       return BTN_MINUS;
    default:             return -1;
    }
}

#ifdef __SWITCH__
// Đọc tay cầm thẳng bằng libnx, không mở joystick của SDL: SDL2 bản Switch tự bật màn hình "Tay cầm" của hệ thống
// (hidLaShowControllerSupportForSystem) mỗi khi tay cầm đổi kiểu (tháo Joy-Con, chỉ còn 1 Joy-Con...).
// Số nút gửi đi giữ đúng như SDL (joy_map, keybind_from_joy).
#define PAD_COUNT    9      // người chơi 1..8 + cầm tay
#define PAD_HANDHELD 8
#define PAD_BUTTONS  24

static PadState pads[PAD_COUNT];
static Uint32 pad_down[PAD_COUNT];      // bit i = nút i (số của SDL) đang giữ

// 1 Joy-Con cầm ngang: nút của Joy-Con -> số nút SDL (cùng bảng với SDL2 bản Switch)
typedef struct {
    u64 mask;
    int button;
} PadMap;

static const PadMap left_joy[] = {
    { HidNpadButton_Down, 0 },         { HidNpadButton_Left, 1 },
    { HidNpadButton_Right, 2 },        { HidNpadButton_Up, 3 },
    { HidNpadButton_LeftSL, 8 },       { HidNpadButton_LeftSR, 9 },
    { HidNpadButton_StickL, 10 },      { HidNpadButton_Minus, 11 },
    { HidNpadButton_StickLUp, 12 },    { HidNpadButton_StickLRight, 13 },
    { HidNpadButton_StickLDown, 14 },  { HidNpadButton_StickLLeft, 15 },
};
static const PadMap right_joy[] = {
    { HidNpadButton_X, 0 },            { HidNpadButton_A, 1 },
    { HidNpadButton_Y, 2 },            { HidNpadButton_B, 3 },
    { HidNpadButton_RightSL, 8 },      { HidNpadButton_RightSR, 9 },
    { HidNpadButton_StickR, 10 },      { HidNpadButton_Plus, 11 },
    { HidNpadButton_StickRDown, 12 },  { HidNpadButton_StickRLeft, 13 },
    { HidNpadButton_StickRUp, 14 },    { HidNpadButton_StickRRight, 15 },
};

static Uint32 pad_read(PadState *pad) {
    padUpdate(pad);
    u64 b = padGetButtons(pad);
    // Đủ nút (cầm tay, 2 Joy-Con, Pro Controller): số nút SDL = bit của HidNpadButton
    if (pad->style_set & HidNpadStyleSet_NpadFullCtrl)
        return (Uint32)(b & ((1u << PAD_BUTTONS) - 1));
    const PadMap *map = pad->style_set & HidNpadStyleTag_NpadJoyLeft ? left_joy : right_joy;
    Uint32 out = 0;
    for (int i = 0; i < (int)SDL_arraysize(left_joy); i++) {
        if (b & map[i].mask)
            out |= 1u << map[i].button;
    }
    return out;
}

void input_init(void) {
    // borealis đã gọi padConfigureInput. Cho chế độ cầm tay chạy cả khi không gắn Joy-Con nào (chơi bằng cảm ứng)
    hidSetNpadHandheldActivationMode(HidNpadHandheldActivationMode_None);
    for (int i = 0; i < PAD_COUNT; i++)
        padInitializeWithMask(&pads[i], 1ull << (i == PAD_HANDHELD ? HidNpadIdType_Handheld : HidNpadIdType_No1 + i));
}

void input_exit(void) {
}

void input_poll(void (*send)(SDL_Event *e)) {
    for (int i = 0; i < PAD_COUNT; i++) {
        Uint32 now = pad_read(&pads[i]), changed = now ^ pad_down[i];
        pad_down[i] = now;
        for (int b = 0; changed && b < PAD_BUTTONS; b++) {
            if (!(changed & (1u << b)))
                continue;
            bool down = now & (1u << b);
            SDL_Event e;
            memset(&e, 0, sizeof(e));
            e.type = down ? SDL_JOYBUTTONDOWN : SDL_JOYBUTTONUP;
            e.jbutton.timestamp = SDL_GetTicks();
            e.jbutton.which = i;
            e.jbutton.button = (Uint8)b;
            e.jbutton.state = down ? SDL_PRESSED : SDL_RELEASED;
            send(&e);
        }
    }
}

bool input_has_controller(void) {
    for (int i = 0; i < PAD_HANDHELD; i++) {
        if (pads[i].active_id_mask)
            return true;
    }
    // Cầm tay luôn hoạt động (ActivationMode_None): phải xem có gắn Joy-Con không
    return pads[PAD_HANDHELD].active_handheld
        && (pads[PAD_HANDHELD].attributes & (HidNpadAttribute_IsLeftConnected | HidNpadAttribute_IsRightConnected));
}
#else
static void open_joystick(int index) {
    if (index < 0 || index >= MAX_JOYSTICKS || joysticks[index])
        return;
    joysticks[index] = SDL_JoystickOpen(index);
}

void input_init(void) {
    SDL_InitSubSystem(SDL_INIT_JOYSTICK);
    SDL_JoystickEventState(SDL_ENABLE);
    for (int i = 0; i < SDL_NumJoysticks(); i++)
        open_joystick(i);
}

void input_exit(void) {
    for (int i = 0; i < MAX_JOYSTICKS; i++) {
        if (joysticks[i])
            SDL_JoystickClose(joysticks[i]);
        joysticks[i] = NULL;
    }
}

// Desktop có bàn phím. J2ME_NX_NO_PAD=1: giả lập Switch không có tay cầm
bool input_has_controller(void) {
    return !SDL_getenv("J2ME_NX_NO_PAD");
}
#endif

static void source_change(int btn, bool down) {
    if (btn < 0)
        return;
    sources_down[btn] += down ? 1 : -1;
    if (sources_down[btn] < 0)
        sources_down[btn] = 0;
}

void input_handle_event(const SDL_Event *e) {
    switch (e->type) {
    case SDL_KEYDOWN:
        if (!e->key.repeat)
            source_change(key_to_button(e->key.keysym.sym), true);
        break;
    case SDL_KEYUP:
        source_change(key_to_button(e->key.keysym.sym), false);
        break;
    case SDL_JOYBUTTONDOWN:
    case SDL_JOYBUTTONUP:
        if (e->jbutton.button < JOY_MAP_LEN)
            source_change(joy_map[e->jbutton.button], e->type == SDL_JOYBUTTONDOWN);
        break;
#ifndef __SWITCH__
    case SDL_JOYDEVICEADDED:
        open_joystick(e->jdevice.which);
        break;
#endif
    default:
        break;
    }
}

static bool is_direction(int b) {
    return b == BTN_UP || b == BTN_DOWN || b == BTN_LEFT || b == BTN_RIGHT;
}

void input_update(void) {
    Uint32 now = SDL_GetTicks();
    for (int b = 0; b < BTN_COUNT; b++) {
        bool down = sources_down[b] > 0;
        pressed[b] = false;

        if (down && !held[b]) {
            pressed[b] = true;
            next_repeat[b] = now + REPEAT_DELAY_MS;
        } else if (down && is_direction(b) && SDL_TICKS_PASSED(now, next_repeat[b])) {
            pressed[b] = true;
            next_repeat[b] = now + REPEAT_RATE_MS;
        }
        held[b] = down;
    }
}

bool input_pressed(Button b) {
    return pressed[b];
}

bool input_held(Button b) {
    return held[b];
}

bool input_any_held(void) {
    for (int b = 0; b < BTN_COUNT; b++) {
        if (sources_down[b] > 0)
            return true;
    }
    return false;
}
