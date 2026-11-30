#include <lib/gamepad.h>
#include <lib/window.h>
#include <platform/ime.h>
#include <platform/log.h>
#include <platform/sync.h>
#include <platform/time.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>

namespace win32
{

namespace
{

// Typed text goes out one key message per this interval, so the game's 64-entry key queue never overflows.
const uint64_t TypingIntervalUs = 20000;
// The longest text typed outside a known field (the pilot name holds 19 characters).
const uint32_t TextLength = 20;

// A key message, or a WM_CHAR when character is set.
struct TypedKey
{
    controls::KeyCode   key;
    bool                down;
    char                character;
};

// The text field the game edits (editText).
struct Field
{
    bool        active;
    bool        shown;          // the keyboard was opened for it
    char16_t    title[pf::ime::MaxTitleLength + 1];
    char16_t    text[pf::ime::MaxTextLength + 1];
    uint32_t    length;         // characters in text
    uint32_t    maxLength;
    char        extraChars[64]; // accepted besides letters and digits
    bool        cancellable;    // Escape cancels it
};

// Characters the game's line editor takes as commands.
const char CharBackspace = 0x08;
const char CharEnter = 0x0D;
const char CharEscape = 0x1B;
// End moves the line editor's cursor behind the text.
const controls::KeyCode KeyEnd = { 0x23, 0x4F, true };

// The pump runs on the message thread, at frames and in polls; s_mutex guards everything below.
pf::LwMutex             s_mutex("input");
controls::Mapper        s_mapper;
controls::State         s_state;
uint32_t                s_keysDown;         // controls::Key bits posted down
bool                    s_imeOpen;          // on-screen keyboard requested or shown
bool                    s_imeForField;      // ... for s_field
uint32_t                s_releaseWait;      // buttons held at the end of the keyboard and its typing, until released
uint32_t                s_padInputs;        // inputs of the last pump
Field                   s_field;
std::deque<TypedKey>    s_typing;           // key messages of confirmed text not posted yet
uint64_t                s_typedUs;          // when the last one was posted
bool                    s_typedDown[256];   // typed keys down, by DirectInput code
Gamepad::PollHook       s_pollHook;         // not guarded: set before the game starts

// The mouse pointer (Carbon's world map and other mouse menus): 0..1 across the game window's client area. The rear
// touch panel maps onto the whole screen (the cursor goes where the finger is), the right stick moves it, and a
// short tap on the rear panel without sliding is a left click there.
const float PointerSpeed = 0.9f;            // screen widths per second at full right-stick deflection
const float PointerDeadZone = 0.25f;
const uint64_t TapMaxUs = 300000;           // a tap: lifted within this time ...
const float TapMaxSlide = 0.04f;            // ... and moved at most this far (fraction of the panel)
const uint64_t ClickHoldUs = 120000;        // the DirectInput mouse button reads down this long after a tap
float                   s_pointerX = 0.5f, s_pointerY = 0.5f;
uint64_t                s_pointerUs;        // last pointer update
bool                    s_touching;         // a finger is on the rear panel
uint64_t                s_touchStartUs;
float                   s_touchStartX, s_touchStartY;
bool                    s_touchSlid;
uint64_t                s_clickUntilUs;     // DirectInput mouse button 0 down until then
int                     s_clientWidth = 640, s_clientHeight = 480;
float                   s_mouseReadX = 0.5f, s_mouseReadY = 0.5f;   // pointer at the last DirectInput read
bool                    s_commitWithKeys = false;   // Gamepad::setTextCommitKeys: Enter / Escape as key presses
bool                    s_pointerEnabled = true;    // Gamepad::setPointerEnabled: menus and maps only
bool                    s_mapScreen = false;        // Gamepad::setMapScreen: a world map is in control
// On a map the pointer stays inside this border; a finger in the border (or the right stick pushing the pointer
// against it) pushes the left stick that way, which scrolls the map (the user: the left stick and d-pad scroll it).
const float MapEdge = 0.10f;
// The rear panel is far wider than tall (1920 x 781): top and bottom get a deeper border and a softer start, else
// scrolling up / down felt harsh (the user).
const float MapEdgeY = 0.15f;
float                   s_edgeX, s_edgeY;           // the left-stick push, -1..1

void copyText(char16_t* target, const char* source, uint32_t maxLength)
{
    uint32_t length = 0;
    for (; source[length] && length < maxLength; ++length)
        target[length] = char16_t(uint8_t(source[length]));
    target[length] = 0;
}

void postKey(const controls::KeyCode& key, bool down)
{
    Window::pushKey(key.vk, key.scancode, key.extended, down);
}

// Posts the changes from s_keysDown to held: releases in reverse key order, then presses in key order.
void postKeys(uint32_t held)
{
    const uint32_t released = s_keysDown & ~held;
    const uint32_t pressed = held & ~s_keysDown;
    for (int key = controls::KeyCount - 1; key >= 0; --key)
    {
        if (released & (uint32_t(1) << key))
            postKey(controls::keyCode(controls::Key(key)), false);
    }
    for (int key = 0; key < controls::KeyCount; ++key)
    {
        if (pressed & (uint32_t(1) << key))
            postKey(controls::keyCode(controls::Key(key)), true);
    }
    s_keysDown = held;
}

void queueKey(const controls::KeyCode& key)
{
    s_typing.push_back(TypedKey{ key, true, 0 });
    s_typing.push_back(TypedKey{ key, false, 0 });
}

void queueChar(char character)
{
    s_typing.push_back(TypedKey{ controls::KeyCode{ 0, 0, false }, false, character });
}

// Empties s_field: cursor to the end, then one Backspace per character.
void queueClear()
{
    queueKey(KeyEnd);
    for (uint32_t i = 0; i < s_field.length; ++i)
        queueChar(CharBackspace);
}

// Types confirmed text as one WM_CHAR per character (the game's line editor reads only WM_CHAR), at most maxLength
// characters, and ends it with a carriage return, which commits the field. Into a field it replaces the field's text
// and keeps only the characters the field takes.
void queueText(const char* text, uint32_t maxLength, bool field)
{
    if (field)
        queueClear();
    uint32_t typed = 0;
    for (const char* c = text; *c && typed < maxLength; ++c)
    {
        const bool alphanumeric = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9');
        const bool printable = x86::reg8(*c) >= 0x20 && x86::reg8(*c) < 0x7f;
        const bool allowed = printable && (!field || alphanumeric || strchr(s_field.extraChars, *c));
        if (!allowed)
        {
            pf::logInfo("input: '%c' cannot be typed", *c);
            continue;
        }
        queueChar(*c);
        ++typed;
    }
    if (s_commitWithKeys)
        queueKey(controls::keyCode(controls::KeyEnter));
    else
        queueChar(CharEnter);
}

// The game cancels a field on Escape. A field that refuses that is emptied and committed instead, which the game
// treats as no text entered.
void queueCancel()
{
    if (s_field.cancellable)
    {
        if (s_commitWithKeys)
            queueKey(controls::keyCode(controls::KeyEscape));
        else
            queueChar(CharEscape);
        return;
    }
    queueClear();
    queueChar(CharEnter);
}

void openIme(bool forField)
{
    if (forField)
        s_imeOpen = pf::ime::requestOpen(s_field.title, s_field.text, s_field.maxLength);
    else
        s_imeOpen = pf::ime::requestOpen(u"Text", u"", TextLength);
    s_imeForField = s_imeOpen && forField;
}

void updateIme()
{
    char text[pf::ime::MaxTextLength + 1];
    const pf::ime::Result result = pf::ime::takeResult(text, sizeof(text));
    if (result == pf::ime::ResultPending)
        return;
    const bool field = s_imeForField;
    s_imeOpen = false;
    s_imeForField = false;
    if (field && !s_field.active)
        return;     // the field closed meanwhile
    if (result == pf::ime::ResultConfirmed)
        queueText(text, field ? s_field.maxLength : TextLength, field);
    else if (result == pf::ime::ResultCancelled && field)
        queueCancel();
}

void typeNext(uint64_t now)
{
    if (s_typing.empty() || now - s_typedUs < TypingIntervalUs)
        return;
    const TypedKey typed = s_typing.front();
    s_typing.pop_front();
    if (typed.character)
    {
        Window::pushChar(x86::reg8(typed.character));
    }
    else
    {
        s_typedDown[typed.key.dik()] = typed.down;
        postKey(typed.key, typed.down);
    }
    s_typedUs = now;
}

// Under s_mutex: moves the pointer and turns a rear-panel tap into a click (window messages at the pointer).
void updatePointer(const controls::PadSample& pad, uint64_t now, bool busy)
{
    const float dt = s_pointerUs ? std::min(float(now - s_pointerUs) * 1e-6f, 0.1f) : 0.0f;
    s_pointerUs = now;
    if (!s_pointerEnabled)
    {
        s_touching = false;     // a touch that began while driving never clicks
        s_clickUntilUs = 0;
        s_edgeX = s_edgeY = 0.0f;
        return;
    }
    const auto stick = [](float v)
    {
        const float a = std::fabs(v);
        if (a <= PointerDeadZone)
            return 0.0f;
        const float t = (a - PointerDeadZone) / (1.0f - PointerDeadZone);
        return (v < 0.0f ? -t : t) * t;     // squared: fine steps near the centre
    };
    s_pointerX += stick(pad.sticks[2]) * PointerSpeed * dt;
    s_pointerY += stick(pad.sticks[3]) * PointerSpeed * dt * float(s_clientWidth) / float(s_clientHeight);
    if (pad.rearTouch)
    {
        s_pointerX = pad.rearX;
        s_pointerY = pad.rearY;
        if (!s_touching)
        {
            s_touching = true;
            s_touchStartUs = now;
            s_touchStartX = pad.rearX;
            s_touchStartY = pad.rearY;
            s_touchSlid = false;
        }
        else if (std::fabs(pad.rearX - s_touchStartX) > TapMaxSlide || std::fabs(pad.rearY - s_touchStartY) > TapMaxSlide)
        {
            s_touchSlid = true;
        }
    }
    else if (s_touching)
    {
        s_touching = false;
        if (!busy && !s_touchSlid && now - s_touchStartUs <= TapMaxUs)
        {
            const x86::reg32 x = x86::reg32(std::lround(s_pointerX * float(s_clientWidth - 1)));
            const x86::reg32 y = x86::reg32(std::lround(s_pointerY * float(s_clientHeight - 1)));
            const x86::reg32 at = (y << 16) | (x & 0xffff);
            const x86::reg32 window = Window::focus();
            Window::postMessage(window, 0x0200, 0, at);            // WM_MOUSEMOVE
            Window::postMessage(window, 0x0201, 0x0001, at);       // WM_LBUTTONDOWN, MK_LBUTTON
            Window::postMessage(window, 0x0202, 0, at);            // WM_LBUTTONUP
            s_clickUntilUs = now + ClickHoldUs;
        }
    }
    s_edgeX = s_edgeY = 0.0f;
    if (s_mapScreen)
    {
        const auto edge = [](float v, float border)
        {
            if (v < border)
                return -(border - v) / border;
            if (v > 1.0f - border)
                return (v - (1.0f - border)) / border;
            return 0.0f;
        };
        if (pad.rearTouch)
        {
            s_edgeX = edge(pad.rearX, MapEdge);
            // Up: the first version's 10 % border (the user: back to normal); down: 15 %.
            s_edgeY = pad.rearY < 0.5f ? edge(pad.rearY, MapEdge) : edge(pad.rearY, MapEdgeY);
        }
        else
        {
            const float sx = stick(pad.sticks[2]), sy = stick(pad.sticks[3]);
            if ((s_pointerX <= MapEdge && sx < 0.0f) || (s_pointerX >= 1.0f - MapEdge && sx > 0.0f))
                s_edgeX = sx;
            if ((s_pointerY <= MapEdge && sy < 0.0f) || (s_pointerY >= 1.0f - MapEdgeY && sy > 0.0f))
                s_edgeY = sy;
        }
        // A push the menus' stick threshold surely sees, growing towards the panel's edge.
        const auto firm = [](float v, float least)
        { return v == 0.0f ? 0.0f : (v < 0.0f ? -1.0f : 1.0f) * (least + (1.0f - least) * std::fabs(v)); };
        s_edgeX = s_edgeX == 0.0f ? 0.0f : (s_edgeX < 0.0f ? -1.0f : 1.0f) * std::max(std::fabs(s_edgeX), 0.6f);  // as tested
        s_edgeY = s_edgeY < 0.0f ? -std::max(-s_edgeY, 0.6f) : firm(s_edgeY, 0.45f);   // up as left / right
        s_pointerX = std::min(std::max(s_pointerX, MapEdge), 1.0f - MapEdge);
        s_pointerY = std::min(std::max(s_pointerY, MapEdge), 1.0f - MapEdgeY);
    }
    s_pointerX = std::min(std::max(s_pointerX, 0.0f), 1.0f);
    s_pointerY = std::min(std::max(s_pointerY, 0.0f), 1.0f);
}

// Under s_mutex. While the on-screen keyboard is up or its text is being typed, and until the buttons held at its end
// are released (a button that closed the keyboard does not reach the game), the pad holds no keys or buttons. The
// rear touch halves are not waited for.
// While a field is edited with the keyboard closed, Cross opens it and Circle cancels the field; neither reaches the
// game then.
// Run 415: the game polls several times per frame (DirectInput GetDeviceState for each device and the window
// messages); each poll read the pad and the rear panel with two system calls (~0.5 % of the game thread). Within
// PumpIntervalUs of the last read the state is kept.
const uint64_t PumpIntervalUs = 2000;

void pump()
{
    const uint64_t now = pf::ticksUs();
    static uint64_t s_lastPump = 0;
    if (s_lastPump && now - s_lastPump < PumpIntervalUs)
        return;
    s_lastPump = now;
    const controls::PadSample pad = controls::readPad();
    const uint32_t pressed = pad.inputs & ~s_padInputs;
    s_padInputs = pad.inputs;
    controls::State state = s_mapper.update(pad, now);
    if (s_imeOpen || !s_typing.empty())
        s_releaseWait = pad.inputs & ~(controls::bit(controls::RearL2) | controls::bit(controls::RearR2)
                                     | controls::bit(controls::RearL3) | controls::bit(controls::RearR3));
    else
        s_releaseWait &= pad.inputs;
    const bool busy = s_imeOpen || !s_typing.empty() || s_releaseWait != 0;
    updatePointer(pad, now, busy);
    if (s_edgeX != 0.0f || s_edgeY != 0.0f)
    {
        state.axes[controls::AxisX] = std::min(std::max(state.axes[controls::AxisX] + s_edgeX, -1.0f), 1.0f);
        state.axes[controls::AxisY] = std::min(std::max(state.axes[controls::AxisY] + s_edgeY, -1.0f), 1.0f);
    }
    if (!busy && s_field.active && !s_field.shown)
    {
        openIme(true);
        s_field.shown = s_imeOpen;
    }
    else if (!busy && state.openIme)
    {
        openIme(s_field.active);
    }
    else if (!busy && s_field.active && (pressed & (controls::bit(controls::Circle) | controls::bit(controls::Triangle))))
    {
        queueCancel();
    }
    else if (!busy && s_field.active && (pressed & controls::bit(controls::Cross)))
    {
        openIme(true);
    }
    if (s_field.active)
        state.buttons &= ~(controls::buttonMask(controls::Circle) | controls::buttonMask(controls::Triangle)
                           | controls::buttonMask(controls::Cross));
    else
        state.keys = 0;     // the d-pad's Left / Right keys are for a text field's cursor: Carbon steers with them
    if (busy)
    {
        state.buttons = 0;
        state.keys = 0;
        state.pov = -1;
        memset(state.axes, 0, sizeof(state.axes));
    }
    postKeys(state.keys);
    if (s_imeOpen)
        updateIme();
    typeNext(now);
    s_state = state;
}

}

void Gamepad::pointer(int clientWidth, int clientHeight, int* x, int* y)
{
    pf::LwLockGuard lock(s_mutex);
    pump();
    if (clientWidth > 0 && clientHeight > 0)
    {
        s_clientWidth = clientWidth;
        s_clientHeight = clientHeight;
    }
    *x = int(std::lround(s_pointerX * float(s_clientWidth - 1)));
    *y = int(std::lround(s_pointerY * float(s_clientHeight - 1)));
}

void Gamepad::setPointerEnabled(bool enabled)
{
    pf::LwLockGuard lock(s_mutex);
    if (enabled != s_pointerEnabled)
        pf::logInfo("input: pointer (rear touch, right stick) %s", enabled ? "on: menu or map" : "off: driving");
    s_pointerEnabled = enabled;
}

void Gamepad::setMapScreen(bool map)
{
    pf::LwLockGuard lock(s_mutex);
    s_mapScreen = map;
}

void Gamepad::mouseState(int* dx, int* dy, bool* button)
{
    pf::LwLockGuard lock(s_mutex);
    pump();
    *dx = int(std::lround((s_pointerX - s_mouseReadX) * float(s_clientWidth)));
    *dy = int(std::lround((s_pointerY - s_mouseReadY) * float(s_clientHeight)));
    s_mouseReadX = s_pointerX;
    s_mouseReadY = s_pointerY;
    *button = pf::ticksUs() < s_clickUntilUs;
}

x86::reg32 Input::getButtonCount() const
{
    return 0;
}

x86::reg32 Input::getAxesCount() const
{
    return 0;
}

// DIDEVTYPE_KEYBOARD, DIDEVTYPEKEYBOARD_PCENH.
x86::reg32 Keyboard::getDeviceType() const
{
    return 0x0403;
}

// DI8DEVTYPE_KEYBOARD, DI8DEVTYPEKEYBOARD_PCENH.
x86::reg32 Keyboard::getDeviceType8() const
{
    return 0x0413;
}

x86::reg32 Keyboard::getButtonCount() const
{
    return 128;
}

void Keyboard::getState(x86::reg8 (&keys)[256])
{
    pf::LwLockGuard lock(s_mutex);
    pump();
    memset(keys, 0, sizeof(keys));
    for (int key = 0; key < controls::KeyCount; ++key)
    {
        if (s_keysDown & (uint32_t(1) << key))
            keys[controls::keyCode(controls::Key(key)).dik()] = 0x80;
    }
    for (int code = 0; code < 256; ++code)
    {
        if (s_typedDown[code])
            keys[code] = 0x80;
    }
}

// DIDEVTYPE_MOUSE, DIDEVTYPEMOUSE_TRADITIONAL.
x86::reg32 Mouse::getDeviceType() const
{
    return 0x0202;
}

// DI8DEVTYPE_MOUSE, DI8DEVTYPEMOUSE_TRADITIONAL.
x86::reg32 Mouse::getDeviceType8() const
{
    return 0x0212;
}

x86::reg32 Mouse::getButtonCount() const
{
    return 3;
}

x86::reg32 Mouse::getAxesCount() const
{
    return 3;
}

Gamepad::Gamepad(x86::reg32 gamepadIndex)
    :   m_index(gamepadIndex)
{
    // DirectInput defaults: range 0..65535, no dead zone, saturation at full deflection.
    for (AxisProperties& axis : m_axisProperties)
        axis = { 0, 65535, 0, 10000 };
}

Gamepad::~Gamepad()
{
}

x86::reg32 Gamepad::getCount()
{
    return 1;
}

x86::reg32 Gamepad::getButtonCount() const
{
    return controls::joystickButtonCount();
}

x86::reg32 Gamepad::getAxesCount() const
{
    return controls::presentAxisCount();
}

x86::reg32 Gamepad::getDeviceType() const
{
    return controls::JoystickDeviceType;
}

// DI8DEVTYPE_GAMEPAD, DI8DEVTYPEGAMEPAD_STANDARD.
x86::reg32 Gamepad::getDeviceType8() const
{
    return 0x0215;
}

// The left stick is shaped as a whole with the properties of lX, the right stick (lZ = X, lRz = Y) as a whole with
// those of lRz; absent axes read centred.
void Gamepad::getState(x86::reg32* buttons, x86::sreg32 (&axes)[controls::AxisCount], int* pov)
{
    controls::State state;
    {
        pf::LwLockGuard lock(s_mutex);
        pump();
        state = s_state;
    }
    float shaped[controls::AxisCount] = {};
    const AxisProperties& left = m_axisProperties[controls::AxisX];
    controls::shapeStick(state.axes[controls::AxisX], state.axes[controls::AxisY], left.deadZone, left.saturation,
                         &shaped[controls::AxisX], &shaped[controls::AxisY]);
    const AxisProperties& right = m_axisProperties[controls::AxisRz];
    controls::shapeStick(state.axes[controls::AxisZ], state.axes[controls::AxisRz], right.deadZone, right.saturation,
                         &shaped[controls::AxisZ], &shaped[controls::AxisRz]);
    *pov = state.pov;
    *buttons = state.buttons;
    if (s_pollHook)
        s_pollHook(buttons, pov);
    for (int axis = 0; axis < controls::AxisCount; ++axis)
    {
        const AxisProperties& properties = m_axisProperties[axis];
        const float position = (shaped[axis] + 1.0f) * 0.5f;
        const float range = float(properties.max) - float(properties.min);
        axes[axis] = x86::sreg32(std::lround(float(properties.min) + position * range));
    }
}

void Gamepad::setPollHook(PollHook hook)
{
    s_pollHook = hook;
}

void Gamepad::updateKeys()
{
    pf::LwLockGuard lock(s_mutex);
    pump();
}

void Gamepad::editText(const char* title, const char* text, uint32_t maxLength, const char* extraChars,
                       bool cancellable)
{
    pf::LwLockGuard lock(s_mutex);
    if (!s_field.active)
    {
        s_field.active = true;
        s_field.shown = false;
        pf::logInfo("input: text field \"%s\" \"%s\" (%u characters, also \"%s\"%s)", title, text, unsigned(maxLength),
                    extraChars, cancellable ? "" : ", no cancel");
    }
    copyText(s_field.title, title, pf::ime::MaxTitleLength);
    copyText(s_field.text, text, pf::ime::MaxTextLength);
    s_field.length = uint32_t(strnlen(text, pf::ime::MaxTextLength));
    s_field.maxLength = maxLength;
    snprintf(s_field.extraChars, sizeof(s_field.extraChars), "%s", extraChars);
    s_field.cancellable = cancellable;
}

void Gamepad::setTextCommitKeys(bool keys)
{
    pf::LwLockGuard lock(s_mutex);
    s_commitWithKeys = keys;
}

void Gamepad::endTextEdit()
{
    pf::LwLockGuard lock(s_mutex);
    if (!s_field.active)
        return;
    s_field.active = false;
    if (s_imeForField)
        pf::ime::requestClose();
    pf::logInfo("input: text field closed");
}

}
