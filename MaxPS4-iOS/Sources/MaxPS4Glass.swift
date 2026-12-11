import SwiftUI

// Liquid Glass (iOS 26 and later, built with the iOS 26 SDK: Swift 6.2) for the
// app's own cards, panels and buttons. Built with an older SDK, or run on an
// older iOS, each falls back to the translucent fill the views had before.
extension View {
    /// The view's background in `shape`: glass (optionally tinted), else white
    /// at `fallback` opacity. Never interactive glass: on a button's label it
    /// took the touches and the button never fired (the game's menu button).
    @ViewBuilder
    func maxGlass<S: Shape>(_ shape: S, tint: Color? = nil, fallback: Double = 0.06) -> some View {
#if compiler(>=6.2)
        if #available(iOS 26.0, macOS 26.0, *) {
            self.glassEffect(Glass.regular.tint(tint), in: shape)
        } else {
            self.background(.white.opacity(fallback), in: shape)
        }
#else
        self.background(.white.opacity(fallback), in: shape)
#endif
    }

    /// The same with any fill before iOS 26 (a gradient, a colour).
    @ViewBuilder
    func maxGlass<S: Shape, F: ShapeStyle>(_ shape: S, tint: Color?, fallbackStyle: F) -> some View {
#if compiler(>=6.2)
        if #available(iOS 26.0, macOS 26.0, *) {
            self.glassEffect(Glass.regular.tint(tint), in: shape)
        } else {
            self.background(fallbackStyle, in: shape)
        }
#else
        self.background(fallbackStyle, in: shape)
#endif
    }

    /// A glass button style (prominent: filled with the tint), else bordered.
    @ViewBuilder
    func maxGlassButton(prominent: Bool = false) -> some View {
#if compiler(>=6.2)
        if #available(iOS 26.0, macOS 26.0, *) {
            if prominent { self.buttonStyle(.glassProminent) } else { self.buttonStyle(.glass) }
        } else if prominent {
            self.buttonStyle(.borderedProminent)
        } else {
            self.buttonStyle(.bordered)
        }
#else
        if prominent { self.buttonStyle(.borderedProminent) } else { self.buttonStyle(.bordered) }
#endif
    }
}
