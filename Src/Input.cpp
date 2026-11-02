#include "Input.h"
#include <iostream>
#include <algorithm>

// Initializes keyboard, mouse, gamepad, rumble, and touch state to inactive defaults.
Input::Input()
    : hWnd(nullptr), mouseX(0), mouseY(0), mouseWheelDelta(0), gamepadDeadzone(7849) {
    ZeroMemory(keys, sizeof(keys));
    ZeroMemory(prevKeys, sizeof(prevKeys));
    ZeroMemory(mouseButtons, sizeof(mouseButtons));
    prevGamepadStates.fill({});
    gamepadConnected.fill(false);
    gamepadStates.fill({});
    rumbleActive.fill(false);
}

// Associates input with the application window and makes the cursor visible.
bool Input::Initialize(HWND hWnd) {
    if (!hWnd) {
        std::cerr << "❌ ERROR: Invalid HWND in Input::Initialize." << std::endl;
        return false;
    }

    this->hWnd = hWnd;
    ShowCursor(TRUE);
    return true;
}

// Samples keyboard, cursor, wheel, and XInput state; previous samples support edge queries.
void Input::Update() {
    // ✅ Keyboard
    memcpy(prevKeys, keys, sizeof(keys));
    for (int i = 0; i < 256; ++i) {
        keys[i] = (GetAsyncKeyState(i) & 0x8000) != 0;
    }

    // ✅ Mouse Position
    POINT point;
    GetCursorPos(&point);
    ScreenToClient(hWnd, &point);
    mouseX = point.x;
    mouseY = point.y;

    // ✅ Mouse Wheel Reset
    mouseWheelDelta = 0;

    // ✅ Gamepad Update
    prevGamepadStates = gamepadStates;
    for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
        XINPUT_STATE state;
        ZeroMemory(&state, sizeof(XINPUT_STATE));

        if (XInputGetState(i, &state) == ERROR_SUCCESS) {
            gamepadStates[i] = state;
            gamepadConnected[i] = true;
        }
        else {
            gamepadConnected[i] = false;
            StopGamepadVibration(i); // Stop rumble if disconnected
        }
    }
}

// Stops active rumble motors and restores cursor visibility.
void Input::Shutdown() {
    for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
        StopGamepadVibration(i); // Stop rumble on shutdown
    }
    ShowCursor(TRUE);
}

// ======================
// ✅ Keyboard Handling
// ======================

// Returns the current asynchronous keyboard state for a virtual-key code.
bool Input::IsKeyPressed(unsigned char key) const {
    return keys[key];
}

// Returns true only on the transition from released to pressed.
bool Input::IsKeyJustPressed(unsigned char key) const {
    return keys[key] && !prevKeys[key];
}

// Returns true only on the transition from pressed to released.
bool Input::IsKeyJustReleased(unsigned char key) const {
    return !keys[key] && prevKeys[key];
}

// ======================
// ✅ Mouse Handling
// ======================

// Copies the most recently sampled client-area mouse position to the output parameters.
void Input::GetMousePosition(int& x, int& y) const {
    x = mouseX;
    y = mouseY;
}

// Returns the wheel delta captured since the last Update reset.
int Input::GetMouseWheelDelta() const {
    return mouseWheelDelta;
}

// Tests the current asynchronous mouse-button state.
bool Input::IsMouseButtonDown(int button) const {
    return (GetAsyncKeyState(button) & 0x8000) != 0;
}

// Tests a mouse-button press edge against the previous sampled button state.
bool Input::IsMouseButtonJustPressed(int button) const {
    return IsMouseButtonDown(button) && !mouseButtons[button];
}

// Tests a mouse-button release edge against the previous sampled button state.
bool Input::IsMouseButtonJustReleased(int button) const {
    return !IsMouseButtonDown(button) && mouseButtons[button];
}

// ======================
// ✅ Gamepad Handling
// ======================

// Returns whether the controller index is valid and connected in the latest XInput sample.
bool Input::IsGamepadConnected(int controllerId) const {
    if (controllerId < 0 || controllerId >= XUSER_MAX_COUNT) return false;
    return gamepadConnected[controllerId];
}

// Tests a current XInput button mask for a connected controller.
bool Input::IsGamepadButtonPressed(int controllerId, WORD button) const {
    if (!IsGamepadConnected(controllerId)) return false;
    return (gamepadStates[controllerId].Gamepad.wButtons & button) != 0;
}

// Tests an XInput button press edge using current and previous samples.
bool Input::IsGamepadButtonJustPressed(int controllerId, WORD button) const {
    if (!IsGamepadConnected(controllerId)) return false;
    const WORD currentButtons = gamepadStates[controllerId].Gamepad.wButtons;
    const WORD previousButtons = prevGamepadStates[controllerId].Gamepad.wButtons;
    return (currentButtons & button) != 0 && (previousButtons & button) == 0;
}

// Tests an XInput button release edge using current and previous samples.
bool Input::IsGamepadButtonJustReleased(int controllerId, WORD button) const {
    if (!IsGamepadConnected(controllerId)) return false;
    const WORD currentButtons = gamepadStates[controllerId].Gamepad.wButtons;
    const WORD previousButtons = prevGamepadStates[controllerId].Gamepad.wButtons;
    return (currentButtons & button) == 0 && (previousButtons & button) != 0;
}

// Returns the normalized, deadzone-filtered left-stick horizontal axis.
float Input::GetGamepadLeftStickX(int controllerId) const {
    return NormalizeStickValue(gamepadStates[controllerId].Gamepad.sThumbLX, gamepadDeadzone);
}

// Returns the normalized, deadzone-filtered left-stick vertical axis.
float Input::GetGamepadLeftStickY(int controllerId) const {
    return NormalizeStickValue(gamepadStates[controllerId].Gamepad.sThumbLY, gamepadDeadzone);
}

// Returns the normalized, deadzone-filtered right-stick horizontal axis.
float Input::GetGamepadRightStickX(int controllerId) const {
    return NormalizeStickValue(gamepadStates[controllerId].Gamepad.sThumbRX, gamepadDeadzone);
}

// Returns the normalized, deadzone-filtered right-stick vertical axis.
float Input::GetGamepadRightStickY(int controllerId) const {
    return NormalizeStickValue(gamepadStates[controllerId].Gamepad.sThumbRY, gamepadDeadzone);
}

// Returns the left trigger as a 0..1 byte-normalized value.
float Input::GetGamepadLeftTrigger(int controllerId) const {
    return gamepadStates[controllerId].Gamepad.bLeftTrigger / 255.0f;
}

// Returns the right trigger as a 0..1 byte-normalized value.
float Input::GetGamepadRightTrigger(int controllerId) const {
    return gamepadStates[controllerId].Gamepad.bRightTrigger / 255.0f;
}

// Removes the configured deadzone and scales a signed XInput axis to a float.
float Input::NormalizeStickValue(SHORT value, SHORT deadzone) const {
    if (abs(value) < deadzone) return 0.0f;
    return static_cast<float>(value) / 32767.0f;
}

// ======================
// ✅ Controller Rumble
// ======================

// Sends clamped-by-cast motor speeds to a connected controller and marks rumble active.
void Input::SetGamepadVibration(int controllerId, float leftMotor, float rightMotor) {
    if (!IsGamepadConnected(controllerId)) return;

    XINPUT_VIBRATION vibration;
    ZeroMemory(&vibration, sizeof(XINPUT_VIBRATION));

    vibration.wLeftMotorSpeed = static_cast<WORD>(leftMotor * 65535.0f);
    vibration.wRightMotorSpeed = static_cast<WORD>(rightMotor * 65535.0f);

    XInputSetState(controllerId, &vibration);
    rumbleActive[controllerId] = true;
}

// Sends zero motor speeds when tracked rumble is active.
void Input::StopGamepadVibration(int controllerId) {
    if (!IsGamepadConnected(controllerId) || !rumbleActive[controllerId]) return;

    XINPUT_VIBRATION vibration = { 0 };
    XInputSetState(controllerId, &vibration);
    rumbleActive[controllerId] = false;
}

// ======================
// ✅ Deadzone Adjustment
// ======================

// Clamps and stores the signed-axis deadzone used by stick accessors.
void Input::SetGamepadDeadzone(int deadzone) {
    gamepadDeadzone = std::clamp(deadzone, 0, 32767);
}

// Returns the current stick deadzone in raw XInput units.
int Input::GetGamepadDeadzone() const {
    return gamepadDeadzone;
}

// ======================
// ✅ Touch Input
// ======================

// Returns whether the latest touch message marked touch input active.
bool Input::IsTouchActive() const {
    return touchActive;
}

// Copies the latest touch coordinates captured from a Windows touch message.
void Input::GetTouchPosition(int& x, int& y) const {
    x = touchX;
    y = touchY;
}

// ======================
// ✅ Windows Message Handling
// ======================

// Handles wheel, touch, and focus messages; returns zero after consuming supported messages.
LRESULT Input::ProcessWindowMessage(UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_MOUSEWHEEL:
        mouseWheelDelta = GET_WHEEL_DELTA_WPARAM(wParam);
        break;
    case WM_TOUCH: {
        UINT cInputs = LOWORD(wParam);
        TOUCHINPUT* pInputs = new TOUCHINPUT[cInputs];
        if (GetTouchInputInfo((HTOUCHINPUT)lParam, cInputs, pInputs, sizeof(TOUCHINPUT))) {
            touchX = pInputs[0].x / 100; // Scaling touch position
            touchY = pInputs[0].y / 100;
            touchActive = true;
        }
        delete[] pInputs;
        CloseTouchInputHandle((HTOUCHINPUT)lParam);
        break;
    }
    case WM_KILLFOCUS:
        ZeroMemory(keys, sizeof(keys));
        touchActive = false;
        break;
    default:
        break;
    }
    return 0;
}
