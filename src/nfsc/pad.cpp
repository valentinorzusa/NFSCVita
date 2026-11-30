// The Vita pad's default bindings in Carbon: NFSUG2_VITA's layout (its README, "Controls").
//
// Carbon has no layout for our joystick and used its generic PC one (Triangle gas, R pause). The bindings are 72
// rows at 0xa98700 {name, triples*}; triples 0/1 are the keyboard, 2p+2 / 2p+3 controller port p's primary /
// secondary, each {kind, port, control}. Kinds: 2 button, 4/5 axis -/+. 00689550 writes a port's rows 0..46 with
// the game's defaults (device creation, Controls -> Restore Defaults, a full reset). Layout of the table and the row
// meanings from the Mac port (refs/nfs-carbon-mac, mods/core/nfsc/pad.h, MIT).
//
// The UG2 layout is the DEFAULT, not a rule (as in the Mac port): the first time a port's device exists, its rows
// (the game's own defaults) are remembered; on any frame where rows 0, 1, 4, 5, 6 are exactly those again (a fresh
// profile, Restore Defaults, a profile saved before this layout), the port gets the UG2 layout. A remap on the
// Controls screen makes the rows differ, so it is kept and saved as usual.
//
// Our joystick (src/lib/controls.cpp): buttons 0 Triangle, 1 Circle, 2 Cross, 3 Square, 4 / 5 rear touch upper
// left / right, 6 L, 7 R, 8 Select (tap), 9 Start, 10 / 11 rear touch lower left / right, 12-15 d-pad up, right,
// down, left; axes 0 X / 1 Y = left stick, 2 Z / 5 Rz = right stick.
//
// Setting ug2_layout (default on).

#include <lib/controls.h>
#include <lib/winapp.h>
#include <platform/config.h>
#include <platform/log.h>
#include <x86.h>

#include <cstring>

namespace nfsc
{

namespace
{

const x86::reg32 PadTable = 0x00a98704;     // rows, stride 8: triples pointer
const x86::reg32 PadDevices = 0x00a986d0;   // device per port
const x86::reg32 PadPortCount = 0x00a98948;
const unsigned DefaultRows = 47;
const unsigned MaxPorts = 4;

enum : x86::reg32 { Button = 2, AxisMinus = 4, AxisPlus = 5, RotationMinus = 6, RotationPlus = 7 };
enum : x86::reg32
{
    Triangle = 0, Circle = 1, Cross = 2, Square = 3, RearUpperLeft = 4, RearUpperRight = 5, L = 6, R = 7,
    Select = 8, Start = 9, RearLowerLeft = 10, RearLowerRight = 11, DpadUp = 12, DpadRight = 13, DpadDown = 14,
    DpadLeft = 15
};
const x86::reg32 StickX = 0, StickY = 1;
// The right stick: X on lZ (axis kinds 4/5, control 2) and Y on lRz (rotation kinds 6/7, control 2), as XInput
// pads report it and the Mac port binds rows 33-36 (XtendedInput's Carbon defaults, "menus: right stick").
const x86::reg32 RightStickX = 2, RightStickY = 2;

struct Binding
{
    uint8_t row;
    x86::reg32 kind, control, kind2, control2;
};

// UG2 Vita: R gas, L brake / reverse, left stick steer, Cross handbrake, Circle nitrous, Triangle / Square shift
// up / down (UG2 also shifts on the rear upper corners: left out, the user's choice), rear lower corners look back / camera, Select reset car, Start pause;
// menus: d-pad and left stick move, Cross select, Circle back. Carbon only: Speedbreaker on d-pad down, crew on
// d-pad left (UG2's free-roam d-pad shortcuts have no Carbon rows), engage event on d-pad up. Rows 21/22 ("HUD pad
// left / right" in the Mac port) stay unbound: their use is not known and d-pad left is the crew.
const Binding Layout[] =
{
    { 0, Button, R, 0, 0 },                             // gas
    { 1, Button, L, 0, 0 },                             // brake / reverse
    { 2, AxisMinus, StickX, 0, 0 },                     // steer left
    { 3, AxisPlus, StickX, 0, 0 },                      // steer right
    { 4, Button, Cross, 0, 0 },                         // handbrake
    { 5, Button, DpadDown, 0, 0 },                      // Speedbreaker
    { 6, Button, Circle, 0, 0 },                        // nitrous
    { 7, Button, Square, 0, 0 },                        // shift down
    { 8, Button, Triangle, 0, 0 },                      // shift up
    { 18, Button, Select, 0, 0 },                       // reset car
    { 19, Button, DpadLeft, 0, 0 },                     // crew
    { 20, Button, DpadUp, 0, 0 },                       // engage event
    { 24, Button, RearLowerRight, 0, 0 },               // camera
    { 25, Button, RearLowerLeft, 0, 0 },                // look back
    { 28, Button, Start, 0, 0 },                        // pause
    { 29, Button, DpadLeft, AxisMinus, StickX },        // menu left
    { 30, Button, DpadRight, AxisPlus, StickX },        // menu right
    { 31, Button, DpadUp, AxisMinus, StickY },          // menu up
    { 32, Button, DpadDown, AxisPlus, StickY },         // menu down
    { 33, AxisMinus, RightStickX, 0, 0 },               // menu right stick left (world map cursor)
    { 34, AxisPlus, RightStickX, 0, 0 },                // menu right stick right
    { 35, RotationMinus, RightStickY, 0, 0 },           // menu right stick up
    { 36, RotationPlus, RightStickY, 0, 0 },            // menu right stick down
    { 37, Button, Cross, 0, 0 },                        // accept
    { 38, Button, Circle, 0, 0 },                       // back
    { 39, Button, Start, 0, 0 },                        // start
    { 40, Button, L, 0, 0 },                            // menu L
    { 41, Button, R, 0, 0 },                            // menu R
    { 42, Button, R, 0, 0 },                            // FE button 0
    { 43, Button, L, 0, 0 },                            // FE button 1
    { 45, Button, Square, 0, 0 },                       // FE button 4
    { 46, Button, Triangle, 0, 0 },                     // FE button 5
};

// PS2 Custom layout (setting ps2_layout=on): Cross gas, Square brake/reverse, Circle handbrake, Triangle crew,
// L1 nitrous, R1 Speedbreaker, shift up/down unbound for now (ready to re-enable later), Rear UL (L2) camera,
// Rear LL (L3) look back, Select reset car, Start pause, D-pad up engage, left World Map, right SMS;
// menus: Cross accept, Triangle back, L1/R1 tabs, Rear L2/R2 secondary tabs, Square/Circle extra FE buttons.
const Binding Ps2Layout[] =
{
    { 0, Button, Cross, 0, 0 },                         // gas
    { 1, Button, Square, 0, 0 },                        // brake / reverse
    { 2, AxisMinus, StickX, 0, 0 },                     // steer left
    { 3, AxisPlus, StickX, 0, 0 },                      // steer right
    { 4, Button, Circle, 0, 0 },                        // handbrake
    { 5, Button, R, 0, 0 },                             // Speedbreaker (R1)
    { 6, Button, L, 0, 0 },                             // nitrous (L1)
    // Shift down (row 7) and shift up (row 8) intentionally unbound for automatic transmission.
    { 18, Button, Select, 0, 0 },                       // reset car
    { 19, Button, Triangle, 0, 0 },                     // crew (Triangle)
    { 20, Button, DpadUp, 0, 0 },                       // engage event / shop
    { 21, Button, DpadLeft, 0, 0 },                     // HUD pad left (World Map)
    { 22, Button, DpadRight, 0, 0 },                    // HUD pad right (SMS)
    { 24, Button, RearUpperLeft, 0, 0 },                // camera (Rear L2)
    { 25, Button, RearLowerLeft, 0, 0 },                // look back (Rear L3)
    { 28, Button, Start, 0, 0 },                        // pause
    { 29, Button, DpadLeft, AxisMinus, StickX },        // menu left
    { 30, Button, DpadRight, AxisPlus, StickX },        // menu right
    { 31, Button, DpadUp, AxisMinus, StickY },          // menu up
    { 32, Button, DpadDown, AxisPlus, StickY },         // menu down
    { 33, AxisMinus, RightStickX, 0, 0 },               // menu right stick left (world map cursor)
    { 34, AxisPlus, RightStickX, 0, 0 },                // menu right stick right
    { 35, RotationMinus, RightStickY, 0, 0 },           // menu right stick up
    { 36, RotationPlus, RightStickY, 0, 0 },            // menu right stick down
    { 37, Button, Cross, 0, 0 },                        // accept
    { 38, Button, Triangle, 0, 0 },                     // back
    { 39, Button, Start, 0, 0 },                        // start
    { 40, Button, L, 0, 0 },                            // menu L1
    { 41, Button, R, 0, 0 },                            // menu R1
    { 42, Button, RearUpperRight, 0, 0 },               // FE button 0 (Rear R2)
    { 43, Button, RearUpperLeft, 0, 0 },                // FE button 1 (Rear L2)
    { 45, Button, Square, 0, 0 },                       // FE button 4
    { 46, Button, Circle, 0, 0 },                       // FE button 5
};

const unsigned SignatureRows[] = { 0, 1, 4, 5, 6 };

bool s_enabled = true;
bool s_ps2Layout = false;
bool s_haveDefaults[MaxPorts] = {};
x86::reg32 s_defaults[MaxPorts][DefaultRows][2][3];

x86::reg32 triple(win32::WinApplication* app, unsigned row, unsigned slot)
{
    const x86::reg32 rows = app->getMemory<x86::reg32>(PadTable + row * 8);
    return rows ? rows + slot * 12 : 0;
}

void set(win32::WinApplication* app, unsigned port, unsigned row, unsigned secondary, x86::reg32 kind,
         x86::reg32 control)
{
    const x86::reg32 at = triple(app, row, 2 * port + 2 + secondary);
    if (!at)
        return;
    app->getMemory<x86::reg32>(at) = kind;
    app->getMemory<x86::reg32>(at + 4) = kind ? port : 0;
    app->getMemory<x86::reg32>(at + 8) = kind ? control : 0;
}

void apply(win32::WinApplication* app, unsigned port, const Binding* table, size_t count)
{
    for (unsigned row = 0; row < DefaultRows; ++row)
    {
        set(app, port, row, 0, 0, 0);
        set(app, port, row, 1, 0, 0);
    }
    for (size_t i = 0; i < count; ++i)
    {
        const Binding& b = table[i];
        set(app, port, b.row, 0, b.kind, b.control);
        set(app, port, b.row, 1, b.kind2, b.control2);
    }
}

bool snapshot(win32::WinApplication* app, unsigned port, x86::reg32 (&out)[DefaultRows][2][3])
{
    for (unsigned row = 0; row < DefaultRows; ++row)
        for (unsigned s = 0; s < 2; ++s)
        {
            const x86::reg32 at = triple(app, row, 2 * port + 2 + s);
            if (!at)
                return false;
            for (unsigned k = 0; k < 3; ++k)
                out[row][s][k] = app->getMemory<x86::reg32>(at + 4 * k);
        }
    return true;
}

// Rows 0 1 4 5 6 (kind and control of both slots) as the game's defaults put them.
bool isDefault(win32::WinApplication* app, unsigned port)
{
    for (unsigned row : SignatureRows)
        for (unsigned s = 0; s < 2; ++s)
        {
            const x86::reg32 at = triple(app, row, 2 * port + 2 + s);
            if (!at || app->getMemory<x86::reg32>(at) != s_defaults[port][row][s][0]
                || app->getMemory<x86::reg32>(at + 8) != s_defaults[port][row][s][2])
                return false;
        }
    return true;
}

// True when bindings match the UG2 Vita layout or an earlier PS2 Custom revision (v1 or v2 where Crew was on Rear L2),
// so an existing saved profile migrates automatically without wiping the save.
bool isMigratableLayout(win32::WinApplication* app, unsigned port)
{
    static const struct { unsigned row; x86::reg32 control; } Ug2Sig[] = {
        { 0, R }, { 1, L }, { 4, Cross }, { 5, DpadDown }, { 6, Circle }
    };
    static const struct { unsigned row; x86::reg32 control; } Ps2V1Sig[] = {
        { 0, Cross }, { 1, Square }, { 4, Circle }, { 5, RearLowerRight }, { 6, RearUpperRight }
    };
    static const struct { unsigned row; x86::reg32 control; } Ps2V2Sig[] = {
        { 0, Cross }, { 1, Square }, { 4, Circle }, { 5, R }, { 6, L }, { 19, RearUpperLeft }
    };
    auto matches = [&](const auto& sig) {
        for (const auto& e : sig)
        {
            const x86::reg32 at = triple(app, e.row, 2 * port + 2);
            if (!at || app->getMemory<x86::reg32>(at) != Button || app->getMemory<x86::reg32>(at + 8) != e.control)
                return false;
        }
        return true;
    };
    return matches(Ug2Sig) || matches(Ps2V1Sig) || matches(Ps2V2Sig);
}

// The first version of this layout (2026-11-18) also shifted on the rear upper corners (rows 7 / 8 secondary); a
// profile saved with it gets them removed, as long as both are still exactly so.
void dropRearShift(win32::WinApplication* app, unsigned port)
{
    const x86::reg32 down = triple(app, 7, 2 * port + 3), up = triple(app, 8, 2 * port + 3);
    if (!down || !up || app->getMemory<x86::reg32>(down) != Button || app->getMemory<x86::reg32>(up) != Button
        || app->getMemory<x86::reg32>(down + 8) != RearUpperLeft || app->getMemory<x86::reg32>(up + 8) != RearUpperRight)
        return;
    set(app, port, 7, 1, 0, 0);
    set(app, port, 8, 1, 0, 0);
    pf::logInfo("pad: controller %u: rear-touch shifting removed", port);
}

// Rows 33-36 (the right stick in menus: the world map cursor) came with the layout on 2026-11-23; a profile saved
// before has them unbound and gets them, as long as all four are still unbound.
void addRightStick(win32::WinApplication* app, unsigned port)
{
    for (unsigned row = 33; row <= 36; ++row)
    {
        const x86::reg32 at = triple(app, row, 2 * port + 2);
        if (!at || app->getMemory<x86::reg32>(at) != 0)
            return;
    }
    for (const Binding& b : Layout)
        if (b.row >= 33 && b.row <= 36)
            set(app, port, b.row, 0, b.kind, b.control);
    pf::logInfo("pad: controller %u: right stick added for the menus (world map cursor)", port);
}

}

void installPad()
{
    s_ps2Layout = pf::Config::getBool("ps2_layout", false);
    s_enabled = s_ps2Layout || pf::Config::getBool("ug2_layout", true);
    // Readable Vita control names in Carbon's Controls menu instead of generic DirectInput "Button 1..16".
    static const char* const ButtonNames[16] =
    {
        "Triangle", "Circle", "Cross", "Square",
        "Rear L2", "Rear R2", "L1", "R1",
        "Select", "Start", "Rear L3", "Rear R3",
        "D-Pad Up", "D-Pad Right", "D-Pad Down", "D-Pad Left"
    };
    static const char* const AxisNames[win32::controls::AxisCount] =
    {
        "Left Stick X", "Left Stick Y", "Right Stick X", nullptr, nullptr, "Right Stick Y", nullptr, nullptr
    };
    win32::controls::setObjectNames(ButtonNames, 16, AxisNames);
}

// Per Present.
void padPresent(win32::WinApplication* app, x86::CPU&)
{
    if (!s_enabled)
        return;
    x86::reg32 ports = app->getMemory<x86::reg32>(PadPortCount);
    if (ports > MaxPorts)
        ports = MaxPorts;
    for (unsigned port = 0; port < ports; ++port)
    {
        if (!app->getMemory<x86::reg32>(PadDevices + port * 4))
            continue;
        if (!s_haveDefaults[port])
        {
            // The first frame with the device: the game's own defaults (a joystick has a gas binding then).
            if (!snapshot(app, port, s_defaults[port]) || s_defaults[port][0][0][0] == 0)
                continue;
            s_haveDefaults[port] = true;
            pf::logInfo("pad: controller %u: game defaults gas {%u %u}, nitrous {%u %u}", port,
                        unsigned(s_defaults[port][0][0][0]), unsigned(s_defaults[port][0][0][2]),
                        unsigned(s_defaults[port][6][0][0]), unsigned(s_defaults[port][6][0][2]));
        }
        if (s_ps2Layout)
        {
            if (isDefault(app, port) || isMigratableLayout(app, port))
            {
                apply(app, port, Ps2Layout, sizeof(Ps2Layout) / sizeof(Ps2Layout[0]));
                pf::logInfo("pad: controller %u set to the PS2 Custom layout (Triangle Crew, L1 NOS, R1 Speedbreaker)",
                            port);
            }
            else
            {
                addRightStick(app, port);
            }
        }
        else if (isDefault(app, port))
        {
            apply(app, port, Layout, sizeof(Layout) / sizeof(Layout[0]));
            pf::logInfo("pad: controller %u set to the UG2 Vita layout", port);
        }
        else
        {
            dropRearShift(app, port);
            addRightStick(app, port);
        }
        // Log the active race gas & crew bindings once on entry to driving state for verification.
        static bool s_raceLogged = false;
        if (!s_raceLogged && port == 0 && app->getMemory<x86::reg32>(0x00a99bbc) == 6)
        {
            const x86::reg32 gasAt = triple(app, 0, 2);
            const x86::reg32 crewAt = triple(app, 19, 2);
            if (gasAt && crewAt)
            {
                s_raceLogged = true;
                pf::logInfo("pad: race bindings port 0: gas {kind %u port %u ctrl %u}, crew {kind %u port %u ctrl %u}",
                            unsigned(app->getMemory<x86::reg32>(gasAt)),
                            unsigned(app->getMemory<x86::reg32>(gasAt + 4)),
                            unsigned(app->getMemory<x86::reg32>(gasAt + 8)),
                            unsigned(app->getMemory<x86::reg32>(crewAt)),
                            unsigned(app->getMemory<x86::reg32>(crewAt + 4)),
                            unsigned(app->getMemory<x86::reg32>(crewAt + 8)));
            }
        }
    }
}

}
