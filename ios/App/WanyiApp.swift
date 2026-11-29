import SwiftUI

@main
struct WanyiApp: App {
    @StateObject private var settings: AgentSettings
    @StateObject private var session: AgentSession
    @Environment(\.scenePhase) private var scenePhase

    init() {
        let settings = AgentSettings()
        _settings = StateObject(wrappedValue: settings)
        _session = StateObject(wrappedValue: AgentSession(settings: settings))
    }

    var body: some Scene {
        WindowGroup {
            ChatView()
                .environmentObject(settings)
                .environmentObject(session)
                .environmentObject(session.wakeListener)
        }
        .onChange(of: scenePhase, initial: true) { _, phase in
            // Listen for the wake word only while the app is in front.
            session.setSceneActive(phase == .active)
        }
    }
}
