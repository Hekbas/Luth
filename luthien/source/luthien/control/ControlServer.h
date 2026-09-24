#pragma once

#include "luth/core/types/LuthTypes.h"

#include <string>

namespace Luth::Control
{
    // Localhost TCP endpoint of the editor control channel: newline-delimited JSON-RPC 2.0, one client at a
    // time, bound to 127.0.0.1 only. Socket IO runs on its own OS thread (never a job worker or fiber); the main
    // thread exchanges messages with it through two lock-free MPMCQueues and never waits on it.
    // see arch/editor.md (Control channel).
    class ControlServer
    {
    public:
        static bool Start(u16 port);
        static void Stop();
        static bool IsRunning();
        static bool HasClient();
        static u16  Port();

        // Main thread. A request carries the client generation it arrived on; a reply to a client that has
        // since disconnected is dropped by the socket thread.
        static bool PopRequest(std::string& text, u32& generation);
        static void PushReply(std::string text, u32 generation);
    };
}
