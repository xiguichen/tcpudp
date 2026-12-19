#include "Client.h"
#include "Log.h"
#include "ClientConfiguration.h"
#include "Crypto.h"
#include "VcProtocol.h"
#include "VirtualChannelFactory.h"
#include "TcpVirtualChannel.h"
#include "Protocol.h"
#include <algorithm>
#include <cstddef>
#include <thread>
#include <format>

bool Client::PrepareVC()
{
    // Serialize setup attempts from Start() and a detached ReconnectVC().
    // Stop() does not take this lock; it cancels the attempt via running=false.
    std::lock_guard<std::recursive_mutex> prepareLock(prepareMutex);

    log_info("Preparing virtual channel...");

    // Start from a clean slate. A previous attempt (e.g. a Start() where PrepareVC
    // succeeded but PrepareUdpSocket failed) may have left a running watchdog, an open
    // VC, and 32 sockets in the member vectors. Without this, sockets accumulate (the
    // next VC would be built from 64+ sockets) and StartWatchdog() below would assign
    // over a still-joinable watchdog thread, calling std::terminate().
    TeardownVc();

    auto cipher = PacketCipher::Create(ClientConfiguration::getInstance()->getEncryptionKey());
    if (cipher)
    {
        log_info("End-to-end encryption enabled for virtual channel");
    }

    for (int i = 0; i < VC_TCP_CONNECTIONS; i++)
    {
        if (!running.load(std::memory_order_acquire))
        {
            TeardownVc();
            return false;
        }

        // Create TCP socket here
        SocketFd tcpSocket = SocketCreate(AF_INET, SOCK_STREAM, 0);
        if (tcpSocket == -1)
        {
            log_error("Failed to create TCP socket");
            TeardownVc(); // close any sockets opened earlier this attempt
            return false;
        }

        // Connect to server
        struct sockaddr_in serverAddr{};
        auto ip = ClientConfiguration::getInstance()->getSocketAddress();
        auto port = ClientConfiguration::getInstance()->getPortNumber();

        log_info(std::format("Connecting to server at {}:{}", ip, port));
        serverAddr.sin_family = AF_INET;
        serverAddr.sin_addr.s_addr = inet_addr(ip.c_str());
        serverAddr.sin_port = htons(port);

        // Non-blocking connect with a bounded timeout. A blocking connect() can
        // hang for the OS default (~75s on macOS) against a black-holed SYN,
        // multiplying by 32 sockets and stalling startup/reconnect for minutes.
        // It also ignores shutdown requests while blocked.
        if (SocketConnectNonBlocking(tcpSocket, (struct sockaddr *)&serverAddr, sizeof(serverAddr), 3000) < 0)
        {
            log_error("Failed to connect to server");
            SocketClose(tcpSocket);
            TeardownVc(); // close any sockets opened earlier this attempt
            return false;
        }

        if (!running.load(std::memory_order_acquire))
        {
            SocketClose(tcpSocket);
            TeardownVc();
            return false;
        }

        SocketSetTcpNoDelay(tcpSocket, true);
        // The bind send below must not block forever if the server stops reading.
        SocketSetSendTimeout(tcpSocket, 3000);
        SocketSetReceiveBufferSize(tcpSocket, 512 * 1024);
        SocketSetSendBufferSize(tcpSocket, 128 * 1024);
        // Proactively detect half-open connections (common on macOS) so a silently
        // dead slot is surfaced via keepalive probes instead of only when data flows.
        // Timing is centralized in Socket.h; see the constants for the macOS tuning rationale.
        SocketSetKeepAlive(tcpSocket, true, VC_KEEPALIVE_IDLE_SEC, VC_KEEPALIVE_INTERVAL_SEC,
                           VC_KEEPALIVE_PROBE_COUNT);

        // Assign a unique connection ID for this socket and register it with the server.
        // The server records clientId→connectionId→slotIndex so that when the watchdog
        // reconnects a dead slot, it can tell the server "close connectionId=X" instead
        // of relying on the server having independently detected the disconnection.
        uint32_t connId = nextConnectionId++;

        MsgBind bindMsg{};
        bindMsg.clientId = ClientConfiguration::getInstance()->getClientId();
        bindMsg.connectionId = connId;
        if (cipher)
        {
            cipher->ComputeAuthTag(reinterpret_cast<const uint8_t *>(&bindMsg), offsetof(MsgBind, authTag),
                                   bindMsg.authTag);
        }

        std::vector<char> bindBuffer;
        UvtUtils::AppendMsgBind(bindMsg, bindBuffer, cipher != nullptr);

        if (SendTcpData(tcpSocket, bindBuffer.data(), bindBuffer.size(), 0) <= 0)
        {
            log_error("Failed to send client ID to server");
            SocketClose(tcpSocket);
            TeardownVc(); // close any sockets opened earlier this attempt
            return false;
        }

        log_info(std::format("Sent client ID {} to server with connectionId {}",
                             bindMsg.clientId, connId));

        log_info("Connected to server successfully.");
        tcpSockets.push_back(tcpSocket);
        tcpConnectionIds.push_back(connId);

        // Add delay between connections to give server time to process.
        // Sleep in short slices so Stop()/shutdown is observed promptly instead
        // of blocking the whole startup path for half a second.
        if (i == 0) {
            log_info("Waiting 500ms before establishing second TCP connection...");
            constexpr int WAIT_MS = 500;
            constexpr int SLICE_MS = 50;
            for (int waited = 0; waited < WAIT_MS && running.load(std::memory_order_acquire);
                 waited += SLICE_MS) {
                std::this_thread::sleep_for(std::chrono::milliseconds(SLICE_MS));
            }
            if (!running.load(std::memory_order_acquire)) {
                TeardownVc();
                return false;
            }
        }
    }

    // Create virtual channel with the connected sockets
    log_info("Creating virtual channel with connected TCP sockets...");
    auto newVc = VirtualChannelFactory::create(tcpSockets, cipher);
    if (!newVc)
    {
        log_error("Failed to create virtual channel");
        TeardownVc(); // close the 32 sockets we just opened
        return false;
    }

    // Tune for WAN links with out-of-order delivery.
    // Default 4000ms reorder timeout can trigger false timeouts when packets
    // take different paths through the 32 connections on high-RTT links.
    ((TcpVirtualChannel *)newVc.get())->setReorderTimeout(std::chrono::milliseconds(8000));

    // Set up receive callback
    newVc->setReceiveCallback([this](const char *data, size_t size) {
        log_debug(std::format("Virtual channel received {} bytes of data", size));

        struct sockaddr_in remoteAddr{};
        {
            std::lock_guard<std::mutex> lock(remoteUdpMutex);
            remoteAddr = this->remoteUdpAddr;
        }

        log_debug(std::format("Sending data to UDP address: {}:{}", inet_ntoa(remoteAddr.sin_addr), ntohs(remoteAddr.sin_port)));

        // Send under the same lock that Stop()/the receive loop use to close the
        // UDP socket. Loading the fd and sending without it lets close() run in
        // between, so the send can hit a recycled descriptor.
        std::lock_guard<std::mutex> udpLock(udpMutex);
        SocketFd fd = udpSocket.load();
        if (fd != -1)
            SendUdpData(fd, data, size, 0, (struct sockaddr *)&remoteAddr, sizeof(remoteAddr));
    });

    // Setup disconnect callback
    // ReconnectVC calls vc->close() which joins all VC threads. Since this callback
    // is invoked synchronously from a VC read/write thread, running ReconnectVC on
    // that same thread would cause it to join itself — a guaranteed deadlock.
    // Spawning a detached thread lets the VC thread exit normally while reconnection
    // proceeds independently.
    newVc->setDisconnectCallback([this]() {
        log_warnning("Virtual channel disconnected. Attempting reconnection...");
        // Stop the watchdog immediately so its per-slot reconnects don't race
        // with the full ReconnectVC. If we delay this, the watchdog may already
        // be sending MsgBind requests that confuse the server.
        watchdogRunning = false;
        std::thread([this]() {
            if (!this->ReconnectVC()) {
                log_error("Reconnection failed, stopping client");
                this->Stop();
            }
        }).detach();
    });

    // Publish and open under the lock. Publishing first let a concurrent Stop()
    // close the VC before open() ran; open() then restarted the threads on a
    // channel whose closeOnce was already consumed, leaking them and risking
    // null thread resets. Stop() now either sees no VC or a fully-open one.
    bool started = false;
    {
        std::lock_guard<std::mutex> lock(vcMutex);
        if (running.load(std::memory_order_acquire))
        {
            vc = newVc;
            vc->open();
            started = true;
        }
    }
    if (!started)
    {
        // Stop() won the race during the 32-socket setup. Do not publish a
        // channel that nobody owns. close() already closed the owned TCP fds,
        // so clear our bookkeeping to keep TeardownVc() from double-closing them.
        newVc->close();
        tcpSockets.clear();
        tcpConnectionIds.clear();
        return false;
    }

    StartWatchdog();

    return true;
}

bool Client::PrepareUdpSocket()
{
    // Logic to create UDP socket
    log_info("Creating UDP socket...");

    // Create UDP socket here
    SocketFd socket = SocketCreate(AF_INET, SOCK_DGRAM, 0);
    if (socket == -1)
    {
        log_error("Failed to create UDP socket");
        return false;
    }

    // The VC receive callback sends on this socket while holding udpMutex. A
    // blocking sendto() under buffer pressure would hold that lock across Stop()'s
    // close() and prevent the VC threads from being joined. Under backpressure,
    // drop the datagram instead.
    if (SetSocketNonBlocking(socket) != 0)
    {
        log_error("Failed to set UDP socket non-blocking");
        SocketClose(socket);
        return false;
    }

    // A single 1400-byte datagram burst can overflow the default UDP receive
    // buffer while this thread is forwarding to the VC; ask for a large buffer so
    // the kernel applies backpressure instead of silently discarding packets.
    SocketSetReceiveBufferSize(socket, 4 * 1024 * 1024);

    // Allow the local UDP port to be rebound immediately after a restart. Without this,
    // a quick reconnect cycle fails the bind with EADDRINUSE while the previous socket
    // lingers, which cascades into the failed-Start / reconnect storm.
    SocketReuseAddress(socket);

    // Prepare address structure for sending data
    struct sockaddr_in udpAddr{};
    memset(&udpAddr, 0, sizeof(udpAddr));
    auto port = ClientConfiguration::getInstance()->getLocalHostUdpPort();

    log_info(std::format("UDP target address: {}", port));
    udpAddr.sin_family = AF_INET;
    udpAddr.sin_addr.s_addr = inet_addr("0.0.0.0");
    udpAddr.sin_port = htons(port);

    // bind the socket to the address
    int bindResult = SocketBind(socket, (struct sockaddr *)&udpAddr, sizeof(udpAddr));
    if (bindResult < 0)
    {
        log_error("Failed to bind UDP socket");
        SocketClose(socket);
        return false;
    }

    // Do not publish the fd until it is fully bound. If Stop() won the race while
    // we were binding, close the local socket instead of leaving an fd that no
    // thread owns.
    bool stored = false;
    {
        std::lock_guard<std::mutex> lock(udpMutex);
        if (running.load(std::memory_order_acquire))
        {
            udpSocket.store(socket);
            stored = true;
        }
    }
    if (!stored)
    {
        log_info("Client stopped while preparing UDP socket");
        SocketClose(socket);
        return false;
    }

    log_info("UDP socket created and bound successfully.");

    // Start receiving data in a loop. Use a bounded poll instead of a blocking
    // recvfrom(): on macOS/BSD close()/shutdown() from another thread does not
    // reliably wake a blocked recv, so Stop() would leave the main thread (and
    // the process) hung in this loop.
    char buffer[2500];
    while (running.load(std::memory_order_acquire))
    {
        if (!IsSocketReadable(socket, 250))
            continue;

        struct sockaddr_in srcAddr{};
        socklen_t srcAddrLen = sizeof(srcAddr);
        ssize_t receivedBytes = 0;
        {
            std::lock_guard<std::mutex> lock(udpMutex);
            // Stop() may have closed the socket while we were polling.
            if (!running.load(std::memory_order_acquire) || udpSocket.load() != socket)
                break;
            receivedBytes =
                RecvUdpData(socket, buffer, sizeof(buffer), 0, (struct sockaddr *)&srcAddr, &srcAddrLen);
        }
        if (receivedBytes < 0)
        {
            // Transient errors (EINTR/EWOULDBLOCK) must not trigger the old 10s
            // stall; a dead socket is handled by the next poll returning false.
            log_warnning("UDP receive error, continuing...");
            continue;
        }
        else if (receivedBytes == 0)
        {
            log_info("UDP socket closed");
            break;
        }
        else
        {
            log_debug(std::format("Received {} bytes from UDP socket", receivedBytes));
            {
                std::lock_guard<std::mutex> addrLock(remoteUdpMutex);
                this->remoteUdpAddr = srcAddr;
            }
            // send data to virtual channel
            {
                std::lock_guard<std::mutex> lock(vcMutex);
                if (vc && vc->isOpen()) {
                    vc->send(buffer, receivedBytes);
                }
            }
        }
    }

    // Close the UDP socket on the way out (idempotent with Stop()).
    {
        std::lock_guard<std::mutex> lock(udpMutex);
        SocketFd fd = udpSocket.exchange(-1);
        if (fd != -1)
        {
            SocketShutdown(fd, SHUT_RDWR);
            SocketClose(fd);
        }
    }

    return true;
}

void Client::StopWatchdog()
{
    watchdogRunning = false;
    // Serialize with Stop()/ReconnectVC — both may try to join the watchdog thread.
    // Double-join is undefined behaviour (crash on most implementations).
    std::lock_guard<std::mutex> lock(watchdogMutex);
    if (watchdogThread.joinable())
        watchdogThread.join();
}

void Client::TeardownVc()
{
    // Serialize the whole teardown with PrepareVC(). Without this, Start()'s
    // failure cleanup could clear tcpSockets while a detached ReconnectVC() was
    // between its socket pushes, leaving the new VC with missing/dead slots.
    std::lock_guard<std::recursive_mutex> prepareLock(prepareMutex);

    // Stop the watchdog first so it can't touch the VC while we tear it down, and so a
    // subsequent StartWatchdog() never assigns over a still-joinable std::thread (which
    // would call std::terminate()).
    StopWatchdog();

    bool hadVc = false;
    {
        std::lock_guard<std::mutex> lock(vcMutex);
        if (vc)
        {
            vc->close();
            vc = nullptr;
            hadVc = true;
        }
    }

    // Only close the raw FDs ourselves when no VC owned them. When a VC existed,
    // vc->close() already closed them via TcpConnection::disconnect(); closing again
    // would be a double-close of an FD number the OS may have reassigned.
    if (!hadVc)
    {
        for (SocketFd fd : tcpSockets)
            if (fd != -1)
                SocketClose(fd);
    }
    tcpSockets.clear();
    tcpConnectionIds.clear();
}

void Client::requestStop()
{
    // Async-signal-safe path: an atomic store only. Do not touch the UDP fd
    // here: the signal may interrupt Stop() after it closed (and the OS reused)
    // that fd number, in which case shutdown() would hit an unrelated socket.
    // The receive loop uses a 250ms poll, so it observes this flag promptly.
    running.store(false, std::memory_order_release);
}

void Client::Stop()
{
    log_info("Client stopping...");

    // Wait for a previous Stop() to finish before a new Start() can initialize
    // resources. The setup paths are deliberately not held under this lock so
    // this Stop can still cancel an in-progress connect via running=false.
    std::lock_guard<std::mutex> lifecycleLock(lifecycleMutex);
    running.store(false, std::memory_order_release);

    StopWatchdog();

    {
        std::lock_guard<std::mutex> lock(vcMutex);
        if (vc != nullptr)
        {
            vc->close();
        }
    }

    // Close the UDP socket exactly once. The receive loop does the same, guarded
    // by udpMutex and an atomic exchange, so neither path can double-close.
    {
        std::lock_guard<std::mutex> lock(udpMutex);
        SocketFd udpFd = udpSocket.exchange(-1);
        if (udpFd != -1)
        {
            SocketShutdown(udpFd, SHUT_RDWR);
            SocketClose(udpFd);
        }
    }
}

void Client::Start()
{
    {
        // Do not begin a new session while a detached Stop() is still joining
        // threads or closing fds. Release the lock before setup: Stop() must be
        // able to set running=false to cancel the 32-socket connect.
        std::lock_guard<std::mutex> lifecycleLock(lifecycleMutex);
        running.store(true, std::memory_order_release);
    }
    // Client logic to connect to server would go here
    // For example, create socket, connect, etc.
    log_info("Client started.");

    if (!PrepareVC())
    {
        log_error("Failed to prepare virtual channel");
        TeardownVc(); // don't leave a watchdog/VC running for the next Start()
        return;
    }

    if (!PrepareUdpSocket())
    {
        log_error("Failed to prepare UDP socket");
        // PrepareVC already started the VC + watchdog; tear them down so the next
        // Start()/PrepareVC doesn't assign over a live watchdog thread (std::terminate)
        // or accumulate orphaned connections.
        TeardownVc();
        std::lock_guard<std::mutex> lock(udpMutex);
        SocketFd fd = udpSocket.exchange(-1);
        if (fd != -1)
        {
            SocketShutdown(fd, SHUT_RDWR);
            SocketClose(fd);
        }
        return;
    }

    while (running)
    {
        // Main loop
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

bool Client::ReconnectVC(int maxRetries, int initialBackoffMs)
{
    // Increment the reconnect epoch so any in-flight per-slot reconnect aborts
    // before it can call replaceConnection on the (soon-to-be-destroyed) VC.
    reconnectEpoch.fetch_add(1, std::memory_order_release);

    // Stop the watchdog before tearing down the VC so it doesn't race with us.
    StopWatchdog();

    int retryCount = 0;
    int delayMs = 3000;

    while (running && retryCount < maxRetries) {
        // Take prepareMutex across the close/clear block. PrepareVC() holds it for
        // the entire 32-socket push sequence, so a clear() cannot drop half of a
        // channel that is currently being built (which produced a zero-connection
        // VC in the old bug).
        {
            std::lock_guard<std::recursive_mutex> prepareLock(prepareMutex);

            // Close existing VC
            {
                std::lock_guard<std::mutex> lock(vcMutex);
                if (vc) {
                    vc->close();
                    vc = nullptr;
                }
            }

            // Clear TCP sockets — they were already closed by vc->close() →
            // TcpConnection::disconnect().  SocketClose again would be a double-close:
            // the OS may have reassigned the FD numbers, silently killing new sockets.
            tcpSockets.clear();
            tcpConnectionIds.clear();
        }

        // Wait before reconnect (gives server time to clean up)
        if (!running) break;

        log_warnning(std::format("Waiting {}ms before reconnection attempt {}/{}...",
            delayMs, retryCount + 1, maxRetries));
        // Interruptible wait: shutdown must not be delayed by the full backoff.
        for (int waited = 0; waited < delayMs && running.load(std::memory_order_acquire); waited += 100) {
            std::this_thread::sleep_for(std::chrono::milliseconds(std::min(100, delayMs - waited)));
        }

        // Try to reconnect
        if (PrepareVC()) {
            log_info("Reconnection successful!");
            return true;
        }

        if (!running) break;

        retryCount++;

        // Exponential backoff: 1s, 2s, 4s, 8s, 16s
        delayMs = (retryCount == 1) ? initialBackoffMs : initialBackoffMs * (1 << (retryCount - 1));
    }

    return false;
}

void Client::StartWatchdog()
{
    // Guard against double-start. Caller must stop the previous thread before calling again.
    assert(!watchdogThread.joinable() && "StartWatchdog called with a running watchdog thread");

    // Base per-slot reconnect backoff and its cap. On a flaky link a reconnected slot
    // can drop again within a tick; exponential backoff stops the watchdog from
    // hammering the same slot hundreds of times before the network settles.
    constexpr int SLOT_BACKOFF_BASE_MS = 1000;
    constexpr int SLOT_BACKOFF_MAX_MS = 30000;

    slotLastReconnect.assign(VC_TCP_CONNECTIONS, std::chrono::steady_clock::time_point{});
    slotBackoffMs.assign(VC_TCP_CONNECTIONS, SLOT_BACKOFF_BASE_MS);

    watchdogRunning = true;
    watchdogThread = std::thread([this, SLOT_BACKOFF_BASE_MS, SLOT_BACKOFF_MAX_MS]() {
        while (watchdogRunning.load())
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            if (!watchdogRunning.load())
                break;

            // Read dead slots under a brief lock — don't hold the lock during connect.
            std::vector<int> deadSlots;
            {
                std::lock_guard<std::mutex> lock(vcMutex);
                if (!vc || !vc->isOpen())
                    continue;
                deadSlots = static_cast<TcpVirtualChannel *>(vc.get())->getDeadSlots();
            }

            if (deadSlots.empty())
                continue;

            // Reset backoff for any slot that is currently connected so a healthy slot
            // reconnects promptly the next time it really dies.
            {
                for (int slot = 0; slot < VC_TCP_CONNECTIONS; slot++)
                {
                    if (std::find(deadSlots.begin(), deadSlots.end(), slot) == deadSlots.end())
                        slotBackoffMs[slot] = SLOT_BACKOFF_BASE_MS;
                }
            }

            auto now = std::chrono::steady_clock::now();
            for (int slot : deadSlots)
            {
                if (!watchdogRunning.load())
                    break;

                // Respect per-slot backoff: skip this slot if we reconnected it too recently.
                if (now < slotLastReconnect[slot] + std::chrono::milliseconds(slotBackoffMs[slot]))
                {
                    log_info(std::format("Watchdog: slot {} in reconnect backoff ({}ms), skipping",
                                         slot, slotBackoffMs[slot]));
                    continue;
                }

                slotLastReconnect[slot] = now;
                int backoff = slotBackoffMs[slot];
                slotBackoffMs[slot] = std::min(backoff * 2, SLOT_BACKOFF_MAX_MS);

                ReconnectSingleSlot(slot);
            }
        }
        log_info("Watchdog thread stopped.");
    });
}

bool Client::ReconnectSingleSlot(int slotIndex)
{
    // Capture the epoch at the start. If ReconnectVC increments it while we're
    // working, we must abort — our MsgBind targets the old VC which is about to
    // be destroyed, and calling replaceConnection afterwards could corrupt the
    // brand new VC.
    int epochAtStart = reconnectEpoch.load(std::memory_order_acquire);

    // If the watchdog was stopped (e.g. by disconnect callback), abort immediately.
    // The disconnect callback may already have triggered a full ReconnectVC.
    if (!watchdogRunning.load())
    {
        log_info(std::format("Watchdog: aborting reconnect for slot {} (watchdog stopped)", slotIndex));
        return false;
    }

    log_info(std::format("Watchdog: reconnecting slot {}", slotIndex));

    SocketFd tcpSocket = SocketCreate(AF_INET, SOCK_STREAM, 0);
    if (tcpSocket == -1)
    {
        log_error(std::format("Watchdog: failed to create socket for slot {}", slotIndex));
        return false;
    }

    auto ip = ClientConfiguration::getInstance()->getSocketAddress();
    auto port = ClientConfiguration::getInstance()->getPortNumber();

    struct sockaddr_in serverAddr{};
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_addr.s_addr = inet_addr(ip.c_str());
    serverAddr.sin_port = htons(port);

    // Non-blocking connect with 2s timeout — short enough that dead resend
    // slots don't block the watchdog for more than 2×VC_RESEND_CONN_COUNT seconds total.
    if (SocketConnectNonBlocking(tcpSocket, (struct sockaddr *)&serverAddr, sizeof(serverAddr), 2000) < 0)
    {
        log_error(std::format("Watchdog: failed to connect for slot {}", slotIndex));
        SocketClose(tcpSocket);
        return false;
    }

    // Watchdog may have been stopped while connect was in-flight.
    // Don't send a stale MsgBind to the server.
    if (!watchdogRunning.load() || reconnectEpoch.load(std::memory_order_acquire) != epochAtStart)
    {
        log_info(std::format("Watchdog: aborting reconnect for slot {} (watchdog stopped after connect)", slotIndex));
        SocketClose(tcpSocket);
        return false;
    }

    SocketSetTcpNoDelay(tcpSocket, true);
    SocketSetReceiveBufferSize(tcpSocket, 512 * 1024);
    SocketSetSendBufferSize(tcpSocket, 128 * 1024);
    // Must match PrepareVC(): without keepalive a reconnected slot that goes
    // half-open again (common on macOS) is never detected and becomes a
    // permanent zombie that the scorer routes around but the watchdog can't
    // reap — progressively shrinking the usable connection pool.
    SocketSetKeepAlive(tcpSocket, true, VC_KEEPALIVE_IDLE_SEC, VC_KEEPALIVE_INTERVAL_SEC,
                       VC_KEEPALIVE_PROBE_COUNT);

    // Include the old connection's ID so the server can close it by identity
    // instead of relying on getDeadSlots() timing (which may not have detected
    // the disconnection yet due to half-open TCP or poll latency).
    uint32_t oldConnId = (static_cast<size_t>(slotIndex) < tcpConnectionIds.size())
                             ? tcpConnectionIds[slotIndex]
                             : 0;
    uint32_t newConnId = nextConnectionId++;

    MsgBind bindMsg{};
    bindMsg.clientId = ClientConfiguration::getInstance()->getClientId();
    bindMsg.slotIndex = static_cast<int8_t>(slotIndex);
    bindMsg.connectionId = oldConnId;
    auto cipher = PacketCipher::Create(ClientConfiguration::getInstance()->getEncryptionKey());
    if (cipher)
    {
        cipher->ComputeAuthTag(reinterpret_cast<const uint8_t *>(&bindMsg), offsetof(MsgBind, authTag),
                               bindMsg.authTag);
    }
    std::vector<char> bindBuffer;
    UvtUtils::AppendMsgBind(bindMsg, bindBuffer, cipher != nullptr);

    // Check epoch immediately before sending — ReconnectVC may have started since
    // the earlier check (line 371). If we send a stale MsgBind the server will
    // hot-swap a slot into the old VC, keeping it alive on the server side even
    // after ReconnectVC tears it down.  Then PrepareVC's new connections get
    // rejected as "excess sockets" and we loop forever.
    if (reconnectEpoch.load(std::memory_order_acquire) != epochAtStart)
    {
        log_info(std::format("Watchdog: aborting reconnect for slot {} (epoch changed before MsgBind)", slotIndex));
        SocketClose(tcpSocket);
        return false;
    }

    if (SendTcpData(tcpSocket, bindBuffer.data(), bindBuffer.size(), 0) <= 0)
    {
        log_error(std::format("Watchdog: failed to send MsgBind for slot {}", slotIndex));
        SocketClose(tcpSocket);
        return false;
    }

    // Acquire lock only briefly to hot-swap the connection.
    std::lock_guard<std::mutex> lock(vcMutex);
    if (!vc || !vc->isOpen())
    {
        SocketClose(tcpSocket);
        return false;
    }

    // ReconnectVC may have started while we were connecting. If the epoch changed,
    // the old VC is being torn down — don't splice a fresh socket into a dying VC.
    if (reconnectEpoch.load(std::memory_order_acquire) != epochAtStart)
    {
        log_info(std::format("Watchdog: aborting reconnect for slot {} (epoch changed, ReconnectVC in progress)", slotIndex));
        SocketClose(tcpSocket);
        return false;
    }

    if (static_cast<size_t>(slotIndex) < tcpSockets.size())
    {
        // Don't close tcpSockets[slotIndex] here — TcpConnection::disconnect() (called by
        // the IO thread when it detected the dead connection) already closed the FD via
        // SocketClose(). Calling SocketClose again on the same FD number is a double-close:
        // the OS may have reassigned this FD number to a *different* connection's socket,
        // and we'd silently kill that connection instead. This cascades a single TCP failure
        // into many, eventually killing all 32 connections.
        tcpSockets[slotIndex] = tcpSocket;
    }

    if (static_cast<size_t>(slotIndex) < tcpConnectionIds.size())
    {
        tcpConnectionIds[slotIndex] = newConnId;
    }

    if (!static_cast<TcpVirtualChannel *>(vc.get())->replaceConnection(slotIndex, tcpSocket))
    {
        // The channel started closing between the isOpen() check above and the
        // swap. replaceConnection() closed tcpSocket; don't leave a stale fd in
        // the bookkeeping vector for TeardownVc()/the next reconnect to reuse.
        if (static_cast<size_t>(slotIndex) < tcpSockets.size())
            tcpSockets[slotIndex] = -1;
        log_info(std::format("Watchdog: slot {} reconnect aborted (VC closing).", slotIndex));
        return false;
    }

    log_info(std::format("Watchdog: slot {} reconnected successfully.", slotIndex));
    return true;
}
