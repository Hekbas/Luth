#pragma once

namespace Luth::CrashHandler
{
    // Exit code of a run that died on an assert, abort, CRT error or unhandled exception. Distinct from the
    // harness codes (1 capture failed, 2 errors logged, 3 validation errors, 5 dead asset links) so a script can void it.
    inline constexpr int FatalExitCode = 4;

    using FlushFn = void (*)();

    // Unattended runs only: no fatal path may open a modal dialog (Debug CRT assert box, abort() message,
    // WER fault box). Each one is logged (stderr + every log sink), `flush` runs once so the JSON log
    // reaches disk, and the process terminates with FatalExitCode without running static destructors.
    void InstallHeadless(FlushFn flush);

    // Harness self-test (--fatal-test <kind>, "-job" suffix runs it on a worker fiber): raises one fatal path so a
    // script can prove it exits with no dialog. Exits FatalExitCode: assert, abort, access, overflow, terminate,
    // purecall. Raw status, no log: fastfail, and overflow on a fiber stack. Returns on an unknown kind.
    void TriggerForTest(const char* kind);
}
