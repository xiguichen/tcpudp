#include "TcpVCIoThread.h"
#include "Log.h"
#include "Socket.h"
#include <format>
#include <thread>

using namespace Logger;

static constexpr int IO_POLL_TIMEOUT_MS = 50;
// While a connection is paused on a full receive queue, poll in short slices so
// reading resumes promptly once the reorder thread frees a slot. This is only
// used under overload; the normal path keeps the 50 ms timeout.
static constexpr int PAUSED_POLL_TIMEOUT_MS = 5;

TcpVCIoThread::TcpVCIoThread(std::vector<TcpConnectionSp> connections_,
                              DataCallback dataCallback_,
                              std::function<void(uint64_t)> resendRequestCallback_,
                              std::function<void(const std::vector<uint64_t> &)> missingNotifyCallback_,
                              std::function<void(TcpConnectionSp)> disconnectCallback_,
                              CanAcceptCallback canAcceptCallback_,
                              std::shared_ptr<PacketCipher> cipher_)
    : connections(std::move(connections_)),
      dataCallback(std::move(dataCallback_)),
      resendRequestCallback(std::move(resendRequestCallback_)),
      missingNotifyCallback(std::move(missingNotifyCallback_)),
      disconnectCallback(std::move(disconnectCallback_)),
      canAcceptCallback(std::move(canAcceptCallback_)),
      cipher(std::move(cipher_))
{
    readBuffers.resize(connections.size());
    for (auto &conn : connections)
    {
        if (conn && conn->isConnected())
        {
            SocketFd fd = conn->getSocketFd();
            if (fd != -1)
                SetSocketNonBlocking(fd);
        }
    }
}

TcpVCIoThread::~TcpVCIoThread() = default;

void TcpVCIoThread::replaceConnection(int slot, TcpConnectionSp conn)
{
    if (slot < 0 || static_cast<size_t>(slot) >= connections.size())
        return;
    SetSocketNonBlocking(conn->getSocketFd());
    std::lock_guard<std::mutex> lock(connectionsMutex);
    connections[slot] = conn;
    // Signal run() to refresh its cached snapshot on the next iteration.
    connGeneration.fetch_add(1, std::memory_order_release);
    // readBuffers[slot] is reset on the next run() iteration when the fd change is detected.
}

void TcpVCIoThread::run()
{
    log_info("TcpVCIoThread started");

    const size_t numConns = connections.size();
    std::vector<struct pollfd> pollfds(numConns);
    // Track per-slot fd values so we can detect when a connection is replaced
    // and clear the stale read buffer before the new connection's data arrives.
    std::vector<SocketFd> prevFds(numConns, -1);
    // True while a slot is not being read because its receive queue is full.
    // Leaving the bytes in the socket lets TCP flow control slow the sender
    // down instead of discarding packets and creating a sequence gap.
    std::vector<bool> paused(numConns, false);

    // Cached connection snapshot, refreshed only when replaceConnection() bumps
    // connGeneration. Copying 32 shared_ptrs (plus the mutex lock) every poll cycle
    // was pure overhead on the hot receive path; replacements are rare (reconnects).
    std::vector<TcpConnectionSp> snapshot;
    uint64_t cachedGen = static_cast<uint64_t>(-1);

    while (this->isRunning())
    {
        // Refresh the snapshot only on change. Disconnections are still detected every
        // iteration because the per-slot fd is re-read from the cached shared_ptrs
        // (getSocketFd()/isConnected()) when building pollfds below.
        uint64_t gen = connGeneration.load(std::memory_order_acquire);
        if (gen != cachedGen)
        {
            std::lock_guard<std::mutex> lock(connectionsMutex);
            snapshot = connections;
            cachedGen = gen;
        }

        bool anyPaused = false;
        for (size_t i = 0; i < numConns; i++)
        {
            SocketFd currFd = (snapshot[i] && snapshot[i]->isConnected()) ? snapshot[i]->getSocketFd() : -1;
            // If the fd changed (connection replaced), discard buffered data from the old stream.
            if (currFd != prevFds[i])
            {
                readBuffers[i] = ReadBuffer{};
                prevFds[i] = currFd;
                paused[i] = false;
            }

            if (currFd == -1)
            {
                paused[i] = false;
                pollfds[i].fd = -1;
                pollfds[i].events = 0;
                pollfds[i].revents = 0;
                continue;
            }

            if (!canAccept(static_cast<int>(i)))
            {
                // The reorder thread has not drained this slot's queue yet.
                // Do not recv(): keeping the data in the socket is the
                // backpressure signal, and dropping it would create a hole in
                // the ordered stream.
                paused[i] = true;
            }
            else if (paused[i])
            {
                // Room is available again. Bytes read on an earlier iteration
                // may still be sitting in the local read buffer; poll() will
                // not report those, so parse them now before polling.
                paused[i] = false;
                if (readBuffers[i].available() > 0 && !readFromConnection(static_cast<int>(i), snapshot[i]))
                    paused[i] = true;
            }

            if (paused[i])
            {
                anyPaused = true;
                pollfds[i].fd = -1;
                pollfds[i].events = 0;
                pollfds[i].revents = 0;
            }
            else
            {
                pollfds[i].fd = currFd;
                pollfds[i].events = POLLIN;
                pollfds[i].revents = 0;
            }
        }

        // A paused slot must be retried soon after the consumer frees space;
        // there is no fd event to wake us for that transition.
        int timeoutMs = anyPaused ? PAUSED_POLL_TIMEOUT_MS : IO_POLL_TIMEOUT_MS;
        int ready = SocketPollMany(pollfds.data(), numConns, timeoutMs);
        if (ready < 0)
        {
            log_error("SocketPollMany failed");
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }

        for (size_t i = 0; i < numConns; i++)
        {
            if (pollfds[i].fd == (SocketFd)-1) continue;

            if (pollfds[i].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))
            {
                // Revalidate after poll(): the slot may have been disconnected
                // (and its FD closed/recycled by the OS) while we were blocked.
                // recv()-ing on a recycled FD would steal another connection's
                // bytes and corrupt both streams. readFromConnection() re-checks
                // liveness under the connection's fd mutex as well.
                if (!snapshot[i] || !snapshot[i]->isConnected() ||
                    snapshot[i]->getSocketFd() != pollfds[i].fd)
                {
                    continue;
                }
                if (!readFromConnection(static_cast<int>(i), snapshot[i]))
                    paused[i] = true;
                if (!this->isRunning()) return;
            }
        }
        // No sleep on ready==0: SocketPollMany already blocked up to
        // IO_POLL_TIMEOUT_MS, so the timeout path needs no extra back-off.
    }

    log_info("TcpVCIoThread stopped");
}

bool TcpVCIoThread::parseBufferedPackets(int connIndex, TcpConnectionSp conn, ReadBuffer &buf)
{
    // Parse packets using a read-offset to avoid O(N) erase-from-front on every packet.
    while (buf.available() >= VC_MIN_DATA_PACKET_SIZE)
    {
        uint8_t packetType = static_cast<uint8_t>(buf.begin()[0]);
        switch (static_cast<VcPacketType>(packetType))
        {
        case VcPacketType::DATA:
        {
            if (buf.available() < sizeof(VCDataPacket))
                return true;
            VCDataPacket *pkt = reinterpret_cast<VCDataPacket *>(buf.begin());
            if (pkt->dataLength > VC_MAX_DATA_PAYLOAD_SIZE)
            {
                // Impossible length: the stream is corrupt/desynchronised.
                log_error(std::format("DATA length {} exceeds max {}, dropping connection", pkt->dataLength,
                                      VC_MAX_DATA_PAYLOAD_SIZE));
                buf.data.clear();
                buf.readOffset = 0;
                conn->disconnect();
                if (disconnectCallback)
                    disconnectCallback(conn);
                return true;
            }
            size_t totalSize = sizeof(VCDataPacket) + pkt->dataLength;
            if (buf.available() < totalSize)
                return true;

            // One recv() can carry many packets, so the destination queue may
            // have filled while this buffer was being parsed. Stop before
            // copying the payload; the packet stays in the read buffer.
            if (dataCallback && !canAccept(connIndex))
                return false;

            auto data = std::make_shared<std::vector<char>>(pkt->data, pkt->data + pkt->dataLength);
            if (cipher)
            {
                auto plaintext = std::make_shared<std::vector<char>>();
                if (!cipher->Decrypt(static_cast<uint8_t>(pkt->header.type), pkt->header.messageId,
                                     reinterpret_cast<const char *>(pkt->data), pkt->dataLength, *plaintext))
                {
                    // Authentication failure means either the key is wrong or the
                    // stream was tampered with; neither can be recovered in-place.
                    log_error(std::format(
                        "[VC] Packet authentication failed on conn={} messageId={} length={}, dropping connection",
                        connIndex, pkt->header.messageId, pkt->dataLength));
                    buf.data.clear();
                    buf.readOffset = 0;
                    conn->disconnect();
                    if (disconnectCallback)
                        disconnectCallback(conn);
                    return true;
                }
                data = std::move(plaintext);
            }
            // Do NOT consume the bytes when the consumer is full: the packet is
            // retried after the reorder thread drains a slot. Dropping it here
            // would leave an unrecoverable hole in an otherwise reliable stream.
            if (dataCallback && !dataCallback(pkt->header.messageId, data, connIndex))
                return false;
            buf.consume(totalSize);
            break;
        }
        case VcPacketType::RESEND_REQUEST:
        {
            if (buf.available() < sizeof(VCResendRequest))
                return true;
            VCResendRequest *req = reinterpret_cast<VCResendRequest *>(buf.begin());
            if (resendRequestCallback)
                resendRequestCallback(req->missingMessageId);
            buf.consume(sizeof(VCResendRequest));
            break;
        }
        case VcPacketType::MISSING_NOTIFY:
        {
            if (buf.available() < sizeof(VCHeader) + 1)
                return true;
            VCMissingNotify *notify = reinterpret_cast<VCMissingNotify *>(buf.begin());

            // Reject malformed packet: count must not exceed the fixed-size array in the struct.
            // Without this check, notify->count > 64 causes an out-of-bounds read (UB / CVE risk).
            if (notify->count > VC_MAX_MISSING_IDS_PER_NOTIFY)
            {
                // A desynchronised peer would otherwise keep feeding us a stream
                // we cannot frame. Tear this connection down so the watchdog can
                // rebuild it instead of silently discarding bytes forever.
                log_error(std::format("MISSING_NOTIFY count {} exceeds max {}, dropping connection",
                                      notify->count, VC_MAX_MISSING_IDS_PER_NOTIFY));
                buf.data.clear();
                buf.readOffset = 0;
                conn->disconnect();
                if (disconnectCallback)
                    disconnectCallback(conn);
                return true;
            }

            size_t expectedSize = sizeof(VCHeader) + 1 + notify->count * sizeof(uint64_t);
            if (buf.available() < expectedSize)
                return true;

            std::vector<uint64_t> missingIds(notify->missingIds, notify->missingIds + notify->count);
            if (missingNotifyCallback)
                missingNotifyCallback(missingIds);
            buf.consume(expectedSize);
            break;
        }
        default:
            log_error(std::format("Unknown packet type: {}, dropping connection", packetType));
            // Never try to resynchronise by skipping bytes: every subsequent byte
            // boundary is unknown, so the connection would stay permanently wedged.
            buf.data.clear();
            buf.readOffset = 0;
            conn->disconnect();
            if (disconnectCallback)
                disconnectCallback(conn);
            return true;
        }
    }
    return true;
}

bool TcpVCIoThread::readFromConnection(int connIndex, TcpConnectionSp conn)
{
    if (!conn || !conn->isConnected()) return true;

    auto &buf = readBuffers[connIndex];

    // Parse anything already buffered first (including the packet left behind
    // when this slot was paused on a full queue).
    if (!parseBufferedPackets(connIndex, conn, buf))
        return false;

    char temp[4096];

    // Drain socket using direct recv (socket is already non-blocking; poll() already confirmed POLLIN).
    // conn->recvDirect() holds the FD lock so disconnect() cannot close/recycle
    // the descriptor between the liveness check and recv().
    while (this->isRunning())
    {
        // Do not read ahead of the consumer. TCP flow control will slow the
        // peer instead of us discarding data that cannot be queued.
        if (!canAccept(connIndex))
            return false;

        ssize_t n = conn->recvDirect(temp, sizeof(temp), 0);
        if (n > 0)
        {
            buf.data.insert(buf.data.end(), temp, temp + n);
        }
        else if (n == SOCKET_ERROR_CLOSED)
        {
            log_info("Connection closed");
            conn->disconnect();  // marks connected=false before VC-level callback counts alive conns
            if (disconnectCallback)
                disconnectCallback(conn);
            return true;
        }
        else if (n == SOCKET_ERROR_WOULD_BLOCK || n == SOCKET_ERROR_TIMEOUT ||
                 n == SOCKET_ERROR_INTERRUPTED)
        {
            // Transient: no data right now, or recv was interrupted by a signal.
            // poll() will re-fire POLLIN on the next iteration. EINTR must NOT
            // tear the connection down — it is recoverable.
            break;
        }
        else
        {
            log_error("Read error on connection");
            conn->disconnect();  // same: mark dead before callback
            if (disconnectCallback)
                disconnectCallback(conn);
            return true;
        }

        if (!parseBufferedPackets(connIndex, conn, buf))
            return false;
    }

    return true;
}
