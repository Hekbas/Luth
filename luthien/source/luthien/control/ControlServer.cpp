#include "lepch.h"
#include "luthien/control/ControlServer.h"
#include "luth/jobs/MPMCQueue.h"
#include "luth/memory/MemoryMacros.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <thread>

#pragma comment(lib, "ws2_32.lib")

namespace Luth::Control
{
    namespace
    {
        struct Message
        {
            std::string text;
            u32 generation = 0;
        };

        // A slow client can only fill these; the producer then answers "busy" itself instead of blocking.
        constexpr u32 k_QueueCapacity = 256;
        constexpr std::size_t k_MaxLineBytes = 1u << 20;

        MPMCQueue<Message*, k_QueueCapacity> s_Requests;
        MPMCQueue<Message*, k_QueueCapacity> s_Replies;

        std::thread       s_Thread;
        std::atomic<bool> s_Running{ false };
        std::atomic<bool> s_HasClient{ false };
        std::atomic<u32>  s_Generation{ 0 };
        u16               s_Port = 0;
        SOCKET            s_Listen = INVALID_SOCKET;

        Message* NewMessage(std::string text, u32 generation)
        {
            Message* m = LH_NEW(Memory::Category::Editor, Message);
            m->text = std::move(text);
            m->generation = generation;
            return m;
        }

        bool SendAll(SOCKET s, const std::string& data)
        {
            std::size_t sent = 0;
            while (sent < data.size())
            {
                const int n = send(s, data.data() + sent, static_cast<int>(data.size() - sent), 0);
                if (n == SOCKET_ERROR) return false;
                sent += static_cast<std::size_t>(n);
            }
            return true;
        }

        bool IsJsonObjectLine(const std::string& line)
        {
            const std::size_t first = line.find_first_not_of(" \t");
            return first != std::string::npos && line[first] == '{';
        }

        void Drop(SOCKET& client, std::string& buffer)
        {
            if (client != INVALID_SOCKET) closesocket(client);
            client = INVALID_SOCKET;
            buffer.clear();
            s_HasClient = false;
            ++s_Generation;
        }

        void ThreadMain()
        {
            SOCKET client = INVALID_SOCKET;
            std::string buffer;
            bool firstLine = false;
            char chunk[16 * 1024];

            while (s_Running.load(std::memory_order_relaxed))
            {
                fd_set readable;
                FD_ZERO(&readable);
                FD_SET(s_Listen, &readable);
                if (client != INVALID_SOCKET) FD_SET(client, &readable);
                timeval timeout{ 0, 5000 };   // 5 ms: bounds reply latency, the main thread never waits on it
                const int ready = select(0, &readable, nullptr, nullptr, &timeout);

                if (ready > 0 && FD_ISSET(s_Listen, &readable))
                {
                    sockaddr_in peer{};
                    int len = sizeof(peer);
                    SOCKET incoming = accept(s_Listen, reinterpret_cast<sockaddr*>(&peer), &len);
                    const bool loopback = incoming != INVALID_SOCKET && peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK);
                    if (incoming != INVALID_SOCKET && (!loopback || client != INVALID_SOCKET))
                    {
                        SendAll(incoming, R"({"jsonrpc":"2.0","id":null,"error":{"code":-32000,"message":"control channel busy or not loopback"}})" "\n");
                        closesocket(incoming);
                    }
                    else if (incoming != INVALID_SOCKET)
                    {
                        // A client that stops reading must not wedge this thread (and Stop's join) in send.
                        DWORD sendTimeoutMs = 2000;
                        setsockopt(incoming, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sendTimeoutMs),
                                   sizeof(sendTimeoutMs));
                        client = incoming;
                        firstLine = true;
                        s_HasClient = true;
                    }
                }

                if (ready > 0 && client != INVALID_SOCKET && FD_ISSET(client, &readable))
                {
                    const int n = recv(client, chunk, sizeof(chunk), 0);
                    if (n <= 0) Drop(client, buffer);
                    else
                    {
                        buffer.append(chunk, static_cast<std::size_t>(n));
                        std::size_t nl;
                        while ((nl = buffer.find('\n')) != std::string::npos)
                        {
                            std::string line = buffer.substr(0, nl);
                            buffer.erase(0, nl + 1);
                            if (!line.empty() && line.back() == '\r') line.pop_back();
                            if (line.empty()) continue;
                            // A web page can reach 127.0.0.1 too, but only by speaking HTTP: its first line is a
                            // request line, never a JSON object. Drop such a peer before it sends anything else.
                            if (firstLine && !IsJsonObjectLine(line)) { Drop(client, buffer); break; }
                            firstLine = false;
                            Message* m = NewMessage(std::move(line), s_Generation.load());
                            if (!s_Requests.TryPush(m))
                            {
                                LH_DELETE(Memory::Category::Editor, m);
                                SendAll(client, R"({"jsonrpc":"2.0","id":null,"error":{"code":-32001,"message":"request queue full"}})" "\n");
                            }
                        }
                        if (buffer.size() > k_MaxLineBytes) Drop(client, buffer);
                    }
                }

                Message* reply = nullptr;
                while (s_Replies.TryPop(reply))
                {
                    if (client != INVALID_SOCKET && reply->generation == s_Generation.load())
                        if (!SendAll(client, reply->text + "\n")) Drop(client, buffer);
                    LH_DELETE(Memory::Category::Editor, reply);
                }
            }

            if (client != INVALID_SOCKET) closesocket(client);
            s_HasClient = false;
        }
    }

    bool ControlServer::Start(u16 port)
    {
        if (s_Running) return true;

        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
        {
            LH_LOG(Editor, error, "Control channel: WSAStartup failed");
            return false;
        }

        s_Listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s_Listen != INVALID_SOCKET)
        {
            // Without it another local process can co-bind the port with SO_REUSEADDR and take the connections.
            BOOL exclusive = TRUE;
            setsockopt(s_Listen, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive),
                       sizeof(exclusive));
        }
        sockaddr_in addr{};
        addr.sin_family      = AF_INET;
        addr.sin_port        = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);   // never reachable from another machine
        if (s_Listen == INVALID_SOCKET
            || bind(s_Listen, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR
            || listen(s_Listen, 1) == SOCKET_ERROR)
        {
            LH_LOG(Editor, error, "Control channel: cannot listen on 127.0.0.1:{} (error {})", port, WSAGetLastError());
            if (s_Listen != INVALID_SOCKET) closesocket(s_Listen);
            s_Listen = INVALID_SOCKET;
            WSACleanup();
            return false;
        }

        s_Port = port;
        s_Running = true;
        s_Thread = std::thread(ThreadMain);
        LH_LOG(Editor, info, "Control channel listening on 127.0.0.1:{}", port);
        return true;
    }

    void ControlServer::Stop()
    {
        if (!s_Running) return;
        s_Running = false;
        if (s_Thread.joinable()) s_Thread.join();
        closesocket(s_Listen);
        s_Listen = INVALID_SOCKET;
        WSACleanup();

        Message* m = nullptr;
        while (s_Requests.TryPop(m)) LH_DELETE(Memory::Category::Editor, m);
        while (s_Replies.TryPop(m))  LH_DELETE(Memory::Category::Editor, m);
    }

    bool ControlServer::IsRunning() { return s_Running; }
    bool ControlServer::HasClient() { return s_HasClient; }
    u16  ControlServer::Port()      { return s_Port; }

    bool ControlServer::PopRequest(std::string& text, u32& generation)
    {
        Message* m = nullptr;
        if (!s_Requests.TryPop(m)) return false;
        text = std::move(m->text);
        generation = m->generation;
        LH_DELETE(Memory::Category::Editor, m);
        return true;
    }

    void ControlServer::PushReply(std::string text, u32 generation)
    {
        Message* m = NewMessage(std::move(text), generation);
        // Full only if the socket thread stopped draining (client gone); the reply has nowhere to go.
        if (!s_Replies.TryPush(m)) LH_DELETE(Memory::Category::Editor, m);
    }
}
