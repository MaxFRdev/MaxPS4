import AppKit
import GameController

// The keyboard, by physical key (ANSI key codes): the same places on an
// AZERTY and a QWERTY keyboard, whatever letters they carry.
enum MaxPS4MacKeyMap {
    typealias P = MaxPS4PadState
    static let buttons: [UInt16: UInt32] = [
        126: P.up, 125: P.down, 123: P.left, 124: P.right, // arrows: D-pad
        49: P.cross, 36: P.cross, 76: P.cross,             // Space, Return, keypad Enter
        51: P.circle,                                      // Delete (⌫)
        3: P.square,                                       // F
        15: P.triangle,                                    // R
        12: P.l1, 14: P.r1,                                // A (Q), E
        18: P.l2, 20: P.r2,                                // 1, 3
        8: P.l3, 11: P.r3,                                 // C, B
        48: P.options,                                     // Tab
        17: P.touchpad,                                    // T
    ]
    // Directions on each stick: x right, y down (the PS4's way).
    static let leftStick: [UInt16: (x: Float, y: Float)] = [13: (0, -1), 0: (-1, 0), 1: (0, 1), 2: (1, 0)] // Z Q S D (W A S D)
    static let rightStick: [UInt16: (x: Float, y: Float)] = [34: (0, -1), 38: (-1, 0), 40: (0, 1), 37: (1, 0)] // I J K L

    struct Row: Identifiable { let control: String; let keys: String; var id: String { control } }
    static let help: [Row] = [
        Row(control: "Stick gauche", keys: "Z Q S D (W A S D)"),
        Row(control: "Stick droit", keys: "I J K L"),
        Row(control: "Croix directionnelle", keys: "Flèches"),
        Row(control: "Croix ✕", keys: "Espace ou Entrée"),
        Row(control: "Rond ○", keys: "⌫ (effacer)"),
        Row(control: "Carré □", keys: "F"),
        Row(control: "Triangle △", keys: "R"),
        Row(control: "L1 / R1", keys: "A (Q) / E"),
        Row(control: "L2 / R2", keys: "1 / 3"),
        Row(control: "L3 / R3", keys: "C / B"),
        Row(control: "Options", keys: "Tab"),
        Row(control: "Pavé tactile", keys: "T"),
    ]
}

// What player 1 holds: the keyboard keys pressed in the game window and
// every connected controller, merged into one DualShock 4 state. Used on the
// main thread only (the key monitor and the 120 Hz input poll).
@MainActor final class MaxPS4MacInput {
    private var pressed = Set<UInt16>()
    private var monitor: Any?
    // Échap: the game menu.
    var onEscape: () -> Void = {}
    // Off while the game menu is open: the keys go to the menu then.
    var capturing = true { didSet { if !capturing { pressed.removeAll() } } }

    func start() {
        guard monitor == nil else { return }
        // AppKit calls local monitors on the main thread.
        monitor = NSEvent.addLocalMonitorForEvents(matching: [.keyDown, .keyUp]) { [weak self] event in
            let consumed = MainActor.assumeIsolated { self?.consume(event) ?? false }
            return consumed ? nil : event
        }
    }
    func stop() {
        if let monitor { NSEvent.removeMonitor(monitor) }
        monitor = nil; pressed.removeAll()
    }
    // Keys held when the window loses the focus never get their key up.
    func release() { pressed.removeAll() }

    // True when the key is the game's (the window does not see it).
    private func consume(_ event: NSEvent) -> Bool {
        // ⌘, ⌃ and ⌥ shortcuts (⌘Q, ⌃⌘F) stay with the menus.
        if !event.modifierFlags.intersection([.command, .control, .option]).isEmpty { return false }
        if event.keyCode == 53 {
            if event.type == .keyDown && !event.isARepeat { onEscape() }
            return true
        }
        guard capturing else { return false }
        if event.type == .keyDown { pressed.insert(event.keyCode) } else { pressed.remove(event.keyCode) }
        // Swallowed even when unmapped: no system beep for every key in play.
        return true
    }

    func state() -> MaxPS4PadState {
        typealias P = MaxPS4PadState
        var state = MaxPS4PadState()
        var lx: Float = 0, ly: Float = 0, rx: Float = 0, ry: Float = 0
        for key in pressed {
            if let bit = MaxPS4MacKeyMap.buttons[key] { state.buttons |= bit }
            if let d = MaxPS4MacKeyMap.leftStick[key] { lx += d.x; ly += d.y }
            if let d = MaxPS4MacKeyMap.rightStick[key] { rx += d.x; ry += d.y }
        }
        func clamp(_ value: Float) -> Float { max(-1, min(1, value)) }
        func axis(_ value: Float) -> UInt8 { UInt8(max(0, min(255, ((clamp(value) + 1) * 127.5).rounded()))) }
        func analog(_ value: Float) -> UInt8 { UInt8(max(0, min(255, (value * 255).rounded()))) }
        if state.buttons & P.l2 != 0 { state.l2 = 255 }
        if state.buttons & P.r2 != 0 { state.r2 = 255 }
        state.lx = axis(lx); state.ly = axis(ly); state.rx = axis(rx); state.ry = axis(ry)
        // The most deflected stick wins, keyboard included (dead zone first).
        var left = max(0.1, abs(clamp(lx)) + abs(clamp(ly)))
        var right = max(0.1, abs(clamp(rx)) + abs(clamp(ry)))
        for controller in GCController.controllers() {
            guard let pad = controller.extendedGamepad else { continue }
            var b: UInt32 = 0
            let plx = pad.leftThumbstick.xAxis.value, ply = pad.leftThumbstick.yAxis.value
            let prx = pad.rightThumbstick.xAxis.value, pry = pad.rightThumbstick.yAxis.value
            if pad.dpad.left.isPressed { b |= P.left }
            if pad.dpad.right.isPressed { b |= P.right }
            if pad.dpad.up.isPressed { b |= P.up }
            if pad.dpad.down.isPressed { b |= P.down }
            if pad.buttonA.isPressed { b |= P.cross }
            if pad.buttonB.isPressed { b |= P.circle }
            if pad.buttonX.isPressed { b |= P.square }
            if pad.buttonY.isPressed { b |= P.triangle }
            if pad.buttonMenu.isPressed { b |= P.options }
            if pad.leftShoulder.isPressed { b |= P.l1 }
            if pad.rightShoulder.isPressed { b |= P.r1 }
            if pad.leftTrigger.isPressed { b |= P.l2 }
            if pad.rightTrigger.isPressed { b |= P.r2 }
            if pad.leftThumbstickButton?.isPressed == true { b |= P.l3 }
            if pad.rightThumbstickButton?.isPressed == true { b |= P.r3 }
            // The touchpad click; on other controllers the View/Select button.
            if let dualSense = pad as? GCDualSenseGamepad {
                if dualSense.touchpadButton.isPressed { b |= P.touchpad }
            } else if let dualShock = pad as? GCDualShockGamepad {
                if dualShock.touchpadButton.isPressed { b |= P.touchpad }
            } else if pad.buttonOptions?.isPressed == true { b |= P.touchpad }
            state.buttons |= b
            state.l2 = max(state.l2, analog(pad.leftTrigger.value))
            state.r2 = max(state.r2, analog(pad.rightTrigger.value))
            // Game controllers' Y grows upwards, the PS4's downwards.
            if abs(plx) + abs(ply) > left { left = abs(plx) + abs(ply); state.lx = axis(plx); state.ly = axis(-ply) }
            if abs(prx) + abs(pry) > right { right = abs(prx) + abs(pry); state.rx = axis(prx); state.ry = axis(-pry) }
        }
        return state
    }
}
