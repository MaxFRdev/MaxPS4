import Foundation

@main
struct JITEnvironmentTest {
    static func main() {
        precondition(MaxPS4JITEnvironment.isLiveContainer(environment: ["LC_HOME_PATH": "/container"]))
        precondition(!MaxPS4JITEnvironment.isLiveContainer(environment: [:]))
        let idle = MaxPS4JITFailureDiagnostic.explanation(initializationStatus: -13, memoryState: 0, isLiveContainer: false)
        precondition(idle.contains("EACCES") && idle.contains("pairing file"))
        let container = MaxPS4JITFailureDiagnostic.explanation(initializationStatus: -13, memoryState: 0, isLiveContainer: true)
        precondition(container.contains("LiveContainer") && container.contains("get-task-allow"))
        precondition(MaxPS4JITFailureDiagnostic.explanation(initializationStatus: -13, memoryState: 2, isLiveContainer: false).contains("mailbox"))
        precondition(MaxPS4JITFailureDiagnostic.explanation(initializationStatus: -1, memoryState: 0, isLiveContainer: true).isEmpty)
        print("PASS JIT environment: LiveContainer detection and EACCES explanations point to pairing-file activation")
    }
}
