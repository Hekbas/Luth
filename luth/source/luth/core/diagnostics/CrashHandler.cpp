#include "luthpch.h"
#include "luth/core/diagnostics/CrashHandler.h"
#include "luth/core/diagnostics/StackTrace.h"

#ifdef _WIN32
    #define WIN32_LEAN_AND_MEAN
    #include <Windows.h>
    #include <crtdbg.h>
    #include <psapi.h>
    #include <werapi.h>

    #pragma comment(lib, "wer.lib")

    #include <csignal>
    #include <cstdio>
    #include <cstdlib>
    #include <exception>
#endif

namespace Luth::CrashHandler
{
#ifdef _WIN32
    namespace
    {
        FlushFn            s_Flush = nullptr;
        std::atomic<DWORD> s_FatalThread{ 0 };
        char               s_OverflowMsg[96];

        void WriteStderr(const char* text)
        {
            HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
            if (h == nullptr || h == INVALID_HANDLE_VALUE) return;
            DWORD written = 0;
            WriteFile(h, text, (DWORD)strlen(text), &written, nullptr);
        }

        // Third-party code that ignores a failed allocation faults at a random address: only these numbers show why.
        void LogMemory()
        {
            MEMORYSTATUSEX sys{};
            sys.dwLength = sizeof(sys);
            PROCESS_MEMORY_COUNTERS_EX proc{};
            if (!GlobalMemoryStatusEx(&sys) ||
                !K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&proc), sizeof(proc)))
                return;
            LH_CORE_CRITICAL("Commit memory: {} MB free of {} MB, this process uses {} MB", sys.ullAvailPageFile >> 20,
                             sys.ullTotalPageFile >> 20, proc.PrivateUsage >> 20);
        }

        // The first fatal thread reports; a recursive fatal on it (a crash inside the flush) terminates at
        // once, and a concurrent fatal on another thread parks so the first report is not cut short.
        [[noreturn]] void Die(const char* what, bool withTrace)
        {
            const DWORD self = GetCurrentThreadId();
            DWORD expected = 0;
            if (!s_FatalThread.compare_exchange_strong(expected, self))
            {
                if (expected == self) TerminateProcess(GetCurrentProcess(), FatalExitCode);
                for (;;) Sleep(INFINITE);
            }

            WriteStderr("LUTH FATAL: ");
            WriteStderr(what);
            WriteStderr("\n");
            LH_CORE_CRITICAL("Fatal: {}", what);
            LogMemory();
            if (withTrace) StackTrace::LogStackTrace(2, 24);
            if (s_Flush) s_Flush();
            TerminateProcess(GetCurrentProcess(), FatalExitCode);
            for (;;) Sleep(INFINITE);
        }

        void __cdecl OnAbort(int) { Die("abort() called", true); }

        void __cdecl OnPurecall() { Die("pure virtual function call", true); }

        void __cdecl OnInvalidParameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t)
        {
            Die("CRT invalid parameter", true);
        }

        void OnTerminate()
        {
            std::string what = "std::terminate";
            if (std::exception_ptr ex = std::current_exception())
            {
                try { std::rethrow_exception(ex); }
                catch (const std::exception& e) { what += std::string(" (uncaught: ") + e.what() + ")"; }
                catch (...) { what += " (uncaught non-std exception)"; }
            }
            Die(what.c_str(), true);
        }

    #ifdef _DEBUG
        // Debug CRT asserts and errors report here instead of the Abort/Retry/Ignore box; *ret = 0 keeps
        // the CRT from breaking into a debugger that is not there.
        int __cdecl OnCrtReport(int type, char* msg, int* ret)
        {
            if (ret) *ret = 0;
            if (type == _CRT_WARN) { LH_CORE_WARN("CRT: {}", msg ? msg : ""); return TRUE; }
            Die(msg ? msg : "CRT error", true);
        }

        int __cdecl OnCrtReportW(int type, wchar_t* msg, int* ret)
        {
            char narrow[1024] = {};
            if (msg) WideCharToMultiByte(CP_UTF8, 0, msg, -1, narrow, (int)sizeof(narrow) - 1, nullptr, nullptr);
            return OnCrtReport(type, narrow, ret);
        }
    #endif

        DWORD WINAPI ReportOverflow(LPVOID) { Die(s_OverflowMsg, false); }

        LONG WINAPI OnUnhandled(EXCEPTION_POINTERS* info)
        {
            const DWORD code = info->ExceptionRecord->ExceptionCode;
            if (code == EXCEPTION_STACK_OVERFLOW)
            {
                // Only the guard page is left on this stack, not enough to format a log, so a fresh thread
                // reports. Bounded wait: a lock the overflowed thread holds must not hang the run.
                snprintf(s_OverflowMsg, sizeof(s_OverflowMsg), "stack overflow at %p",
                         info->ExceptionRecord->ExceptionAddress);
                HANDLE t = CreateThread(nullptr, 1 << 20, &ReportOverflow, nullptr, 0, nullptr);
                if (t) WaitForSingleObject(t, 10000);
                TerminateProcess(GetCurrentProcess(), FatalExitCode);
            }

            char msg[96];
            snprintf(msg, sizeof(msg), "unhandled exception 0x%08lX at %p", code,
                     info->ExceptionRecord->ExceptionAddress);
            Die(msg, true);
        }
    }

    void InstallHeadless(FlushFn flush)
    {
        s_Flush = flush;

        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
        _set_error_mode(_OUT_TO_STDERR);
        _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
        // __fastfail (GS cookie, CFG) and a fault the process cannot deliver on its own stack go straight to WER;
        // no UI keeps those from blocking too, though they exit with the raw status and no JSON flush.
        WerSetFlags(WER_FAULT_REPORTING_NO_UI);

    #ifdef _DEBUG
        _CrtSetReportHook2(_CRT_RPTHOOK_INSTALL, &OnCrtReport);
        _CrtSetReportHookW2(_CRT_RPTHOOK_INSTALL, &OnCrtReportW);
        for (int type : { _CRT_WARN, _CRT_ERROR, _CRT_ASSERT })
        {
            _CrtSetReportMode(type, _CRTDBG_MODE_FILE);
            _CrtSetReportFile(type, _CRTDBG_FILE_STDERR);
        }
    #endif

        signal(SIGABRT, &OnAbort);
        _set_purecall_handler(&OnPurecall);
        _set_invalid_parameter_handler(&OnInvalidParameter);
        std::set_terminate(&OnTerminate);
        SetUnhandledExceptionFilter(&OnUnhandled);
    }

    namespace
    {
        // Volatile frame plus a use after the call keeps the recursion from becoming a loop.
        int Recurse(int depth)
        {
            volatile char pad[4096];
            pad[0] = (char)depth;
            return Recurse(depth + 1) + pad[0];
        }

        struct PureBase
        {
            PureBase() { CallPure(); }
            virtual ~PureBase() = default;
            virtual void Pure() = 0;
            void CallPure() { Pure(); }
        };
        struct PureDerived : PureBase { void Pure() override {} };
    }

    void TriggerForTest(const char* kind)
    {
        const std::string_view k = kind;
        LH_CORE_WARN("CrashHandler: --fatal-test {}", k);
        if (k == "assert")         { LH_CORE_ASSERT(false, "fatal-test assert"); abort(); }
        else if (k == "abort")     abort();
        else if (k == "access")    { volatile int* p = nullptr; *p = 1; }
        else if (k == "overflow")  Recurse(0);
        else if (k == "terminate") std::terminate();
        else if (k == "purecall")  { PureDerived d; (void)d; }
        else if (k == "fastfail")  __fastfail(FAST_FAIL_FATAL_APP_EXIT);
    }
#else
    void InstallHeadless(FlushFn) {}
    void TriggerForTest(const char*) {}
#endif
}
