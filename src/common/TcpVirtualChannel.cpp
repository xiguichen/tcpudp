#include "TcpVirtualChannel.h"
#include "Log.h"
#include "NetworkScoreCalculator.h"
#include "VcProtocol.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <string>

static constexpr auto RECEIVE_CALLBACK_SLOW_WARN_MS = std::chrono::milliseconds(50);

void SentDataCache::insert(uint64_t messageId, std::shared_ptr<std::vector<char>> data)
{
    size_t idx = messageId % shards.size();
    auto &shard = shards[idx];
    std::lock_guard<std::mutex> lock(shard.mutex);
    shard.items[messageId] = std::move(data);
    shard.insertionOrder.push_back(messageId);
    if (shard.insertionOrder.size() > capacityPerConn)
    {
        uint64_t oldest = shard.insertionOrder.front();
        shard.insertionOrder.pop_front(); // O(1) with deque
        shard.items.erase(oldest);
    }
}

std::shared_ptr<std::vector<char>> SentDataCache::find(uint64_t messageId)
{
    size_t idx = messageId % shards.size();
    std::lock_guard<std::mutex> lock(shards[idx].mutex);
    auto it = shards[idx].items.find(messageId);
    return it != shards[idx].items.end() ? it->second : nullptr;
}

void SentDataCache::clear()
{
    for (auto &shard : shards)
    {
        std::lock_guard<std::mutex> lock(shard.mutex);
        shard.items.clear();
        shard.insertionOrder.clear();
    }
}

void TcpVirtualChannel::open()
{
    auto selfGuard = shared_from_this();

    auto disconnectCB = [selfGuard](TcpConnectionSp /*unused*/) {
        auto *self = selfGuard.get();
        bool shouldNotify = false;

        {
            std::lock_guard<std::mutex> lock(self->disconnectMutex);

            if (!self->opened) {
                log_debug("Disconnect callback called but VC already closed, skipping.");
                return;
            }

            // Count connections that are still alive.
            // A single-connection drop must not tear down the whole VC.
            int aliveCount = 0;
            for (auto &conn : self->connections)
            {
                if (conn && conn->isConnected())
                    aliveCount++;
            }

            if (aliveCount > 0)
            {
                log_info(std::format("[VC] A connection dropped, {} still alive — VC continues.", aliveCount));
                return;
            }

            // All connections are dead — proceed with full teardown.
            log_warnning("[VC] All TCP connections dead, closing virtual channel.");

            self->opened = false;
            shouldNotify = (self->disconnectCallback != nullptr);

            if (self->sendQueue) {
                self->sendQueue->cancelWait();
            }

            if (self->resendQueue) {
                self->resendQueue->cancelWait();
            }

            if (self->ioThread) {
                self->ioThread->setRunning(false);
            }

            if (self->sendThread) {
                self->sendThread->setRunning(false);
            }

            for (auto &conn : self->connections) {
                if (conn && conn->isConnected()) {
                    conn->disconnect();
                }
            }
        }

        if (shouldNotify && self->disconnectCallback) {
            self->disconnectCallback();
        }
    };

    lastRxMessageId.resize(connections.size(), 0);
    lastRxTime.resize(connections.size());
    lastRxValid.assign(connections.size(), false);

    connReceiveQueues.clear();
    for (size_t i = 0; i < connections.size(); ++i)
    {
        connReceiveQueues.push_back(
            std::make_unique<SpscQueue<DeliveryItem, CONN_RECEIVE_QUEUE_CAPACITY>>());
    }

    connSendStats.clear();
    for (size_t i = 0; i < connections.size(); ++i)
    {
        connSendStats.push_back(std::make_shared<ConnSendStats>());
    }

    messageTracker = std::make_shared<MessageTracker>(connections.size());
    sentDataCache = SentDataCache(connections.size(), 128);

    socketStatuses.clear();
    for (size_t i = 0; i < connections.size(); ++i)
    {
        auto status = std::make_shared<SocketStatus>();
        status->connectionIndex = static_cast<int>(i);
        socketStatuses.push_back(status);
    }

    reorderBuffer.clear();
    deliveryScratch.clear();
    reorderRunning = true;
    reorderThread = std::thread(&TcpVirtualChannel::reorderThreadFunc, this);

    auto dataCb = [selfGuard](const uint64_t messageId, std::shared_ptr<std::vector<char>> data, int sourceConnIndex) {
        return selfGuard->processReceivedData(messageId, data, sourceConnIndex);
    };
    auto resendReqCb = [selfGuard](uint64_t messageId) {
        selfGuard->processResendRequest(messageId);
    };
    auto missingNotifyCb = [selfGuard](const std::vector<uint64_t> &missingIds) {
        selfGuard->processMissingNotify(missingIds);
    };

    {
        std::lock_guard<std::mutex> lock(workerThreadsMutex);
        auto canAcceptCb = [selfGuard](int connIndex) { return selfGuard->canAcceptFromConnection(connIndex); };
        ioThread = std::make_shared<TcpVCIoThread>(
            connections,
            dataCb,
            resendReqCb,
            missingNotifyCb,
            disconnectCB,
            canAcceptCb,
            cipher
        );

        sendThread = std::make_shared<TcpVCSendThread>(
            connections,
            sendQueue,
            resendQueue,
            connSendStats,
            messageTracker,
            socketStatuses,
            disconnectCB
        );
    }

    // Default resendCallback: re-enqueue the original packet with its messageId onto the dedicated
    // resend queue so it is sent over the resend connections (VC_FIRST_RESEND_CONN_INDEX..VC_TCP_CONNECTIONS-1).
    // Callers may override via setResendCallback().
    if (!resendCallback)
    {
        auto weakSelf = std::weak_ptr<TcpVirtualChannel>(shared_from_this());
        resendCallback = [weakSelf](uint64_t messageId, const char *data, size_t size) {
            auto self = weakSelf.lock();
            if (!self || !self->opened.load() || !self->resendQueue) return;
            auto totalPacketSize = sizeof(VCDataPacket) + size;
            auto dataVec = std::make_shared<std::vector<char>>(totalPacketSize);
            VCDataPacket *packet = reinterpret_cast<VCDataPacket *>(dataVec->data());
            packet->header.type = VcPacketType::DATA;
            packet->header.messageId = messageId;
            packet->dataLength = static_cast<uint16_t>(size);
            std::memcpy(packet->data, data, size);
            self->resendQueue->enqueue(dataVec);
        };
    }

    // Default missingNotifyCallback: serialize a VCMissingNotify and send it back to the peer over
    // the existing TCP connections so the sender can respond with resends.
    // Callers may override via setMissingNotifyCallback().
    if (!missingNotifyCallback)
    {
        auto weakSelf = std::weak_ptr<TcpVirtualChannel>(shared_from_this());
        missingNotifyCallback = [weakSelf](const std::vector<uint64_t> &missingIds) {
            auto self = weakSelf.lock();
            if (!self || !self->opened.load() || !self->sendQueue) return;
            size_t count = std::min(missingIds.size(), VC_MAX_MISSING_IDS_PER_NOTIFY);
            size_t packetSize = sizeof(VCHeader) + sizeof(uint8_t) + count * sizeof(uint64_t);
            auto dataVec = std::make_shared<std::vector<char>>(packetSize, 0);
            char *ptr = dataVec->data();
            VCHeader hdr{VcPacketType::MISSING_NOTIFY, 0};
            std::memcpy(ptr, &hdr, sizeof(VCHeader));
            ptr += sizeof(VCHeader);
            *reinterpret_cast<uint8_t *>(ptr) = static_cast<uint8_t>(count);
            ptr += sizeof(uint8_t);
            for (size_t i = 0; i < count; i++)
            {
                std::memcpy(ptr, &missingIds[i], sizeof(uint64_t));
                ptr += sizeof(uint64_t);
            }
            self->sendQueue->enqueue(dataVec);
        };
    }

    // Publish "open" BEFORE the IO thread can observe a dead connection. Otherwise
    // a connection that is already closed at open() time fires disconnectCB while
    // opened is still false, the callback returns early, and the VC is then marked
    // open with zero live connections — no full-disconnect notification ever fires.
    opened.store(true);

    ioThread->start();
    sendThread->start();
}

void TcpVirtualChannel::send(const char *data, size_t size)
{
    if (!opened)
    {
        log_debug("send called on closed channel, ignoring");
        return;
    }
    if (data != nullptr && size > 0)
    {
        const size_t encryptionOverhead = cipher ? PacketCipher::Overhead() : 0;
        const size_t maxPlaintextSize = VC_MAX_DATA_PAYLOAD_SIZE - encryptionOverhead;
        if (size > maxPlaintextSize)
        {
            log_error(std::format("UDP packet size {} exceeds maximum payload size {}, dropping", size,
                                  maxPlaintextSize));
            return;
        }

        auto quesize = this->sendQueue->approxSize();
        if (quesize > SEND_QUEUE_DROP_THRESHOLD)
        {
            ++droppedSendPackets;
            auto now = std::chrono::steady_clock::now();
            if (lastSendDropLogTime.time_since_epoch().count() == 0 ||
                now - lastSendDropLogTime >= std::chrono::seconds(1))
            {
                log_info(std::format("[PERF-DIAG] Send queue depth {} exceeds threshold {}. "
                                     "Dropped {} UDP packet(s) at ingress in the last interval.",
                                     quesize, SEND_QUEUE_DROP_THRESHOLD, droppedSendPackets));
                droppedSendPackets = 0;
                lastSendDropLogTime = now;
            }
            return;
        }

        auto messageId = this->lastSendMessageId.fetch_add(1);
        auto messageIdNetwork = messageId;

        const uint16_t wireLength = static_cast<uint16_t>(size + encryptionOverhead);
        auto totalPacketSize = sizeof(VCDataPacket) + wireLength;
        auto dataVec = std::make_shared<std::vector<char>>(totalPacketSize);

        VCDataPacket *packet = reinterpret_cast<VCDataPacket *>(dataVec->data());
        packet->header.type = VcPacketType::DATA;
        packet->header.messageId = messageIdNetwork;
        packet->dataLength = wireLength;
        if (cipher)
        {
            cipher->Encrypt(static_cast<uint8_t>(VcPacketType::DATA), messageIdNetwork, data, size,
                            reinterpret_cast<char *>(packet->data));
        }
        else
        {
            std::memcpy(packet->data, data, size);
        }

        {
            sentDataCache.insert(messageId, dataVec);
        }

        sendQueue->enqueue(dataVec);
    }
}

bool TcpVirtualChannel::isOpen() const
{
    return opened;
}

void TcpVirtualChannel::close()
{
    // A VC callback can call close() from the send/IO/reorder thread. Joining
    // that same thread from close() (or destroying its thread object while it
    // is still executing) is undefined behaviour. Defer the whole teardown to
    // a fresh thread that owns a strong reference; the callback then returns and
    // its worker can be joined safely.
    if (auto self = weak_from_this().lock())
    {
        // Copy the worker pointers under the lock: another close() may reset them
        // after it joins the workers, while this caller is still checking whether
        // it is running on one of them.
        std::shared_ptr<TcpVCSendThread> send;
        std::shared_ptr<TcpVCIoThread> io;
        {
            std::lock_guard<std::mutex> lock(workerThreadsMutex);
            send = sendThread;
            io = ioThread;
        }

        const auto selfId = std::this_thread::get_id();
        const bool onOwnThread = (send && send->isCurrentThread()) ||
                                 (io && io->isCurrentThread()) ||
                                 reorderThreadId.load(std::memory_order_acquire) == selfId;
        if (onOwnThread)
        {
            std::thread([self]() { self->close(); }).detach();
            return;
        }
    }

    // Idempotent and safe against concurrent calls. Previously the partial
    // teardown below ran on every call (only the thread stop was guarded by
    // opened.exchange), so a second close() from another thread could join an
    // already-joined reorder/send/IO thread — undefined behaviour (terminate).
    std::call_once(closeOnce, [this]() {
        opened.store(false);

        this->sendQueue->cancelWait();
        if (this->resendQueue)
            this->resendQueue->cancelWait();

        log_debug("Closing TcpVirtualChannel connections");

        // Hold replaceMutex for the whole teardown. A slot replacement that
        // passed its isOpen() check just before opened became false must either
        // finish before we snapshot/destroy the worker state, or observe
        // opened == false and close its new fd without installing it.
        {
            std::lock_guard<std::mutex> replaceLock(replaceMutex);

            if (sendThread)
            {
                log_debug("Stopping and joining send thread");
                sendThread->stop();
                sendThread->joinThread();
                log_debug("Send thread stopped and joined");
            }

            if (ioThread)
            {
                log_debug("Stopping and joining IO thread");
                ioThread->stop();
                ioThread->joinThread();
                log_debug("IO thread stopped and joined");
            }

            for (auto &conn : connections)
            {
                if (conn && conn->isConnected())
                    conn->disconnect();
            }

            reorderRunning.store(false);
            reorderCv.notify_all();
            if (reorderThread.joinable())
            {
                // close() can be reached from a VC callback running on the reorder
                // thread (owner destruction). Never self-join; detach instead.
                if (reorderThread.get_id() == std::this_thread::get_id())
                    reorderThread.detach();
                else
                    reorderThread.join();
            }

            if (messageTracker)
            {
                messageTracker->clear();
            }

            sentDataCache.clear();
            reorderBuffer.clear();
            deliveryScratch.clear();
            deliveryScratch.shrink_to_fit();

            // The worker objects hold callbacks that capture a strong self
            // reference. Both workers have been joined, so release them now or
            // the VC and its thread objects form a permanent cycle.
            {
                std::lock_guard<std::mutex> lock(workerThreadsMutex);
                sendThread.reset();
                ioThread.reset();
            }
        }

        // Owner-side cleanup must run for every close path, not only the
        // all-connections-dead notification. Move the callback out first so
        // destroying it cannot invalidate the object while it is running.
        auto teardown = std::move(teardownCallback);
        if (teardown)
        {
            try
            {
                teardown();
            }
            catch (...)
            {
                // A throwing callback must not leave closeOnce half-completed
                // (or terminate the process if close() came from a destructor).
                log_error("Virtual channel teardown callback threw an exception");
            }
        }
    });
}

bool TcpVirtualChannel::canAcceptFromConnection(int connIndex) const
{
    if (connIndex < 0 || static_cast<size_t>(connIndex) >= connReceiveQueues.size())
        return true;
    return !connReceiveQueues[connIndex]->isFull();
}

bool TcpVirtualChannel::processReceivedData(uint64_t messageId, std::shared_ptr<std::vector<char>> data,
                                             int sourceConnIndex)
{
    // The reorder thread is gone once close() has run. Report the packet as
    // consumed so the IO thread can discard it and finish shutting down.
    if (!opened.load(std::memory_order_acquire))
        return true;

    if (sourceConnIndex < 0 || static_cast<size_t>(sourceConnIndex) >= connReceiveQueues.size())
        return true;

    bool enqueued = connReceiveQueues[sourceConnIndex]->try_enqueue({messageId, data, sourceConnIndex});
    if (!enqueued)
    {
        // The IO thread checks canAcceptFromConnection() before reading and
        // before each parse step, and it is the only producer for this queue.
        // The consumer can only free slots, so a failure here means the caller
        // bypassed that check. Treat it as "call me again" (backpressure),
        // never as a reason to lose the packet.
        ++droppedRxPackets;
        auto now = std::chrono::steady_clock::now();
        if (lastRxDropLogTime.time_since_epoch().count() == 0 ||
            now - lastRxDropLogTime >= std::chrono::seconds(1))
        {
            log_warnning(std::format(
                "[VC] connReceiveQueue[{}] unexpectedly full, {} packet(s) deferred (latest messageId={})",
                sourceConnIndex, droppedRxPackets, messageId));
            droppedRxPackets = 0;
            lastRxDropLogTime = now;
        }
        // Wake the consumer so it drains this queue and makes room for the retry.
        reorderCv.notify_one();
        return false;
    }

    reorderEnqueueSeq.fetch_add(1, std::memory_order_release);
    reorderCv.notify_one();
    return true;
}

void TcpVirtualChannel::processResendRequest(uint64_t messageId)
{
    log_debug(std::format("[RESEND] Received resend request for messageId={}", messageId));

    if (messageTracker)
    {
        int connIndex = messageTracker->getConnectionIndex(messageId);
        if (connIndex >= 0 && static_cast<size_t>(connIndex) < socketStatuses.size())
        {
            log_debug(std::format("[RESEND] Marking conn={} as degraded for messageId={}", connIndex, messageId));
            socketStatuses[connIndex]->markDegraded();
        }
    }

    auto dataVec = sentDataCache.find(messageId);

    if (dataVec && resendCallback)
    {
        const VCDataPacket *packet = reinterpret_cast<const VCDataPacket *>(dataVec->data());
        log_debug(std::format("[RESEND] Resending messageId={}", messageId));
        resendCallback(messageId, reinterpret_cast<const char *>(packet->data), packet->dataLength);
    }
    else if (!dataVec)
    {
        log_warnning(std::format("[RESEND] No cached data for messageId={}, cannot resend", messageId));
    }
}

void TcpVirtualChannel::processMissingNotify(const std::vector<uint64_t> &missingIds)
{
    log_info(std::format("[MISSING] Received missing notify for {} messageIds", missingIds.size()));

    // IDs absent from the new notify have been received by the peer — clear them.
    // Also expire entries older than pendingResendTtl so dropped resends can be retried.
    auto now = std::chrono::steady_clock::now();
    std::unordered_set<uint64_t> newMissingSet(missingIds.begin(), missingIds.end());
    for (auto it = pendingResendIds.begin(); it != pendingResendIds.end(); )
    {
        if (newMissingSet.find(it->first) == newMissingSet.end() ||
            (now - it->second) >= pendingResendTtl)
            it = pendingResendIds.erase(it);
        else
            ++it;
    }

    int resent = 0;
    int cacheMiss = 0;
    int skipped = 0;
    for (uint64_t messageId : missingIds)
    {
        if (messageTracker)
        {
            int connIndex = messageTracker->getConnectionIndex(messageId);
            if (connIndex >= 0 && static_cast<size_t>(connIndex) < socketStatuses.size())
            {
                socketStatuses[connIndex]->markDegraded();
            }
        }

        // Skip IDs that were recently enqueued for resend and haven't expired yet.
        if (pendingResendIds.count(messageId))
        {
            skipped++;
            continue;
        }

        auto dataVec = sentDataCache.find(messageId);

        if (dataVec && resendCallback)
        {
            const VCDataPacket *packet = reinterpret_cast<const VCDataPacket *>(dataVec->data());
            resendCallback(messageId, reinterpret_cast<const char *>(packet->data), packet->dataLength);
            pendingResendIds[messageId] = now;
            resent++;
        }
        else if (!dataVec)
        {
            cacheMiss++;
        }
    }

    if (cacheMiss > 0)
        log_warnning(std::format("[MISSING] {} of {} missing messageIds not found in cache (evicted), cannot resend",
                                 cacheMiss, missingIds.size()));
    log_info(std::format("[MISSING] Resent {}/{} missing messages ({} already pending, skipped)",
                         resent, missingIds.size(), skipped));
}

void TcpVirtualChannel::sendMissingNotifications()
{
    if (reorderBuffer.empty() || !gapTimerActive)
    {
        return;
    }

    auto now = std::chrono::steady_clock::now();
    if (now - gapFirstSeen < missingNotifyIntervalMs)
    {
        return;
    }

    // Rate-limit the scan itself. This function is called from the reorder loop
    // on every iteration; without this, once the initial interval elapsed it
    // re-walked the whole gap for every incoming packet (O(gap) per packet).
    if (now - lastNotifyTime < missingNotifyIntervalMs)
    {
        return;
    }
    lastNotifyTime = now;

    // Bound the per-call work even when the gap is enormous. The missing-notify
    // mechanism is a hint (the sender retries via pendingResendIds even if a
    // notify is lost), so scanning a capped prefix is sufficient and prevents a
    // pathological gap from pinning a core.
    static constexpr size_t MAX_SCAN_IDS_PER_NOTIFY = 4096;

    std::vector<uint64_t> missingIds;
    uint64_t scanFrom = reorderBuffer.nextId();
    size_t scanned = 0;
    bool limitReached = false;

    reorderBuffer.forEach([&](uint64_t bufferedId, const std::shared_ptr<std::vector<char>> &, int) {
        if (limitReached || bufferedId <= scanFrom)
            return;

        for (uint64_t id = scanFrom; id < bufferedId; ++id)
        {
            ++scanned;
            if (notifiedMissingIds.find(id) == notifiedMissingIds.end())
            {
                missingIds.push_back(id);
                if (missingIds.size() >= VC_MAX_MISSING_IDS_PER_NOTIFY)
                {
                    limitReached = true;
                    break;
                }
            }
            if (scanned >= MAX_SCAN_IDS_PER_NOTIFY)
            {
                limitReached = true;
                break;
            }
        }
        scanFrom = bufferedId + 1;
    });

    if (!missingIds.empty())
    {
        // Cap the set to prevent unbounded growth under sustained packet loss.
        // Cleared IDs are re-notified next interval if still missing.
        if (notifiedMissingIds.size() > 1000)
            notifiedMissingIds.clear();

        for (auto id : missingIds)
        {
            notifiedMissingIds.insert(id);
        }
        lastNotifyTime = now;

        if (missingNotifyCallback)
        {
            missingNotifyCallback(missingIds);
        }
    }
}

void TcpVirtualChannel::drainReceivedDataMap()
{
    const size_t firstNewItem = deliveryScratch.size();
    reorderBuffer.drain(deliveryScratch);

    for (size_t i = firstNewItem; i < deliveryScratch.size(); ++i)
    {
        notifiedMissingIds.erase(deliveryScratch[i].messageId);
        lastDeliveredConnIndex = deliveryScratch[i].sourceConnIndex;
    }
}

void TcpVirtualChannel::reorderThreadFunc()
{
    reorderThreadId.store(std::this_thread::get_id(), std::memory_order_release);
    log_info("Reorder thread started");

    uint64_t lastProcessedSeq = 0;

    while (reorderRunning.load())
    {
        bool gotAny = false;

        // Snapshot the producer sequence BEFORE draining. If the IO thread
        // enqueues between the drain and the wait below, the sequence is then
        // already greater than this snapshot and the wait predicate stays true.
        // Taking the snapshot after draining loses that wakeup — and with the
        // IO thread paused on a full queue, nothing would ever wake us again.
        lastProcessedSeq = reorderEnqueueSeq.load(std::memory_order_acquire);

        for (size_t i = 0; i < connReceiveQueues.size(); i++)
        {
            DeliveryItem item;
            while (connReceiveQueues[i]->try_dequeue(item))
            {
                if (item.sourceConnIndex >= 0 &&
                    static_cast<size_t>(item.sourceConnIndex) < lastRxMessageId.size())
                {
                    lastRxMessageId[item.sourceConnIndex] = item.messageId;
                    lastRxTime[item.sourceConnIndex] = std::chrono::steady_clock::now();
                    lastRxValid[item.sourceConnIndex] = true;
                }

                // insert() rejects ids below nextId() (already delivered) and
                // duplicates, matching the previous map lookup.
                reorderBuffer.insert(item.messageId, std::move(item.data), item.sourceConnIndex);
                gotAny = true;
            }
        }

        deliveryScratch.clear();
        drainReceivedDataMap();

        if (!reorderBuffer.empty())
        {
            if (!gapTimerActive)
            {
                gapFirstSeen = std::chrono::steady_clock::now();
                gapTimerActive = true;
            }
            else
            {
                auto elapsed = std::chrono::steady_clock::now() - gapFirstSeen;
                if (elapsed >= reorderTimeoutMs)
                {
                    // Collect the first/last buffered ids and the per-connection
                    // distribution in one ascending pass. This only runs on the
                    // slow timeout-recovery path.
                    uint64_t firstBuf = 0;
                    uint64_t lastBuf = 0;
                    int firstBufConn = -1;
                    int lastBufConn = -1;
                    bool haveBuffered = false;
                    std::vector<size_t> bufByConn(connections.size(), 0);
                    size_t bufUnknown = 0;
                    reorderBuffer.forEach(
                        [&](uint64_t id, const std::shared_ptr<std::vector<char>> &, int connIdx) {
                            if (!haveBuffered)
                            {
                                firstBuf = id;
                                firstBufConn = connIdx;
                                haveBuffered = true;
                            }
                            lastBuf = id;
                            lastBufConn = connIdx;
                            if (connIdx >= 0 && static_cast<size_t>(connIdx) < bufByConn.size())
                                bufByConn[connIdx]++;
                            else
                                bufUnknown++;
                        });

                    auto skipTo = firstBuf;
                    auto missingStart = reorderBuffer.nextId();
                    auto missingEnd = (skipTo > 0) ? (skipTo - 1) : 0ULL;
                    auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
                    auto mapSize = reorderBuffer.size();
                    auto lastDelivConn = lastDeliveredConnIndex;

                    auto now = std::chrono::steady_clock::now();

                    int suspectConn = -1;
                    uint64_t suspectLastRx = 0;
                    long long suspectAgeMs = 0;
                    for (size_t i = 0; i < lastRxValid.size(); ++i)
                    {
                        if (!lastRxValid[i] || lastRxMessageId[i] >= missingStart)
                            continue;
                        auto ageMs =
                            std::chrono::duration_cast<std::chrono::milliseconds>(now - lastRxTime[i]).count();
                        if (suspectConn == -1 || lastRxMessageId[i] < suspectLastRx ||
                            (lastRxMessageId[i] == suspectLastRx && ageMs > suspectAgeMs))
                        {
                            suspectConn = static_cast<int>(i);
                            suspectLastRx = lastRxMessageId[i];
                            suspectAgeMs = ageMs;
                        }
                    }

                    reorderBuffer.skipTo(skipTo);
                    notifiedMissingIds.clear(); // skipped IDs are no longer relevant
                    gapTimerActive = false;
                    drainReceivedDataMap(); // appends to deliveryScratch

                    int suspectPendingBytes = -1;
                    if (suspectConn >= 0 && static_cast<size_t>(suspectConn) < connections.size() &&
                        connections[suspectConn])
                    {
                        suspectPendingBytes = SocketBytesAvailable(connections[suspectConn]->getSocketFd());
                    }

                    std::string sendDiag;
                    if (suspectConn >= 0 && static_cast<size_t>(suspectConn) < connections.size() &&
                        connections[suspectConn])
                    {
                        auto &conn = connections[suspectConn];
                        if (conn->diagIsSendInFlight())
                        {
                            auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                             std::chrono::steady_clock::now().time_since_epoch())
                                             .count();
                            sendDiag = std::format(", sendInFlight=true sendMsgId={} sendAgeMs={}",
                                                   conn->diagInFlightMessageId(),
                                                   nowMs - conn->diagInFlightStartMs());
                        }
                        else
                        {
                            sendDiag =
                                std::format(", sendIdle lastSendMsgId={}", conn->diagLastSendCompletedMessageId());
                        }
                    }

                    std::string bufferedSummary;
                    bufferedSummary.reserve(96);
                    bufferedSummary += "bufByConn=[";
                    for (size_t i = 0; i < bufByConn.size(); ++i)
                    {
                        if (i > 0)
                            bufferedSummary += ",";
                        bufferedSummary += std::format("{}:{}", i, bufByConn[i]);
                    }
                    if (bufUnknown > 0)
                        bufferedSummary += std::format(",u:{}", bufUnknown);
                    bufferedSummary += "]";

                    std::string rxSummary;
                    rxSummary.reserve(128);
                    rxSummary += "rx=[";
                    for (size_t i = 0; i < lastRxValid.size(); ++i)
                    {
                        if (i > 0)
                            rxSummary += ",";
                        if (!lastRxValid[i])
                            rxSummary += std::format("{}:-", i);
                        else
                        {
                            auto ageMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastRxTime[i]).count();
                            rxSummary += std::format("{}:{}@{}ms", i, lastRxMessageId[i], ageMs);
                        }
                    }
                    rxSummary += "]";

                    auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     now.time_since_epoch())
                                     .count();
                    std::string txSummary;
                    txSummary.reserve(192);
                    txSummary += "tx=[";
                    for (size_t i = 0; i < connSendStats.size(); ++i)
                    {
                        if (i > 0)
                            txSummary += ",";
                        auto &s = connSendStats[i];
                        if (!s->valid.load(std::memory_order_acquire))
                            txSummary += std::format("{}:-", i);
                        else
                        {
                            auto txAge = nowMs - s->lastTxTimeMs.load(std::memory_order_relaxed);
                            txSummary += std::format("{}:{}@{}ms/n{}/r{}/s{}",
                                                     i,
                                                     s->lastTxMessageId.load(std::memory_order_relaxed),
                                                     txAge,
                                                     s->txCount.load(std::memory_order_relaxed),
                                                     s->reenqueueCount.load(std::memory_order_relaxed),
                                                     s->slowSendCount.load(std::memory_order_relaxed));
                        }
                    }
                    txSummary += "]";

                    log_warnning(std::format(
                        "Reorder timeout ({}ms): skipping messageIds {}-{}, advancing to {}. Buffered={} "
                        "(lastDeliveredConn={}, firstBuffered={} conn={}, lastBuffered={} conn={}, suspectConn={} "
                        "suspectRx={}@{}ms pendingBytes={}{}, {}, {}, {})",
                        elapsedMs, missingStart, missingEnd, skipTo, mapSize, lastDelivConn, firstBuf, firstBufConn,
                        lastBuf, lastBufConn, suspectConn, suspectConn == -1 ? 0ULL : suspectLastRx,
                        suspectConn == -1 ? 0LL : suspectAgeMs, suspectPendingBytes, sendDiag, bufferedSummary,
                        rxSummary, txSummary));
                }
            }
        }
        else
        {
            gapTimerActive = false;
        }

        sendMissingNotifications();

        for (auto &item : deliveryScratch)
        {
            if (receiveCallback)
            {
                auto cbStart = std::chrono::steady_clock::now();
                receiveCallback(item.data->data(), item.data->size());
                auto cbDur = std::chrono::steady_clock::now() - cbStart;
                if (cbDur >= RECEIVE_CALLBACK_SLOW_WARN_MS)
                {
                    auto cbMs = std::chrono::duration_cast<std::chrono::milliseconds>(cbDur).count();
                    log_warnning(std::format("[VC] Slow receiveCallback: messageId={} conn={} bytes={} cbMs={}",
                                             item.messageId, item.sourceConnIndex, item.data->size(), cbMs));
                }
            }
        }

        {
            static constexpr auto HEALTH_LOG_INTERVAL = std::chrono::seconds(10);
            auto now = std::chrono::steady_clock::now();
            if (lastHealthLogTime.time_since_epoch().count() == 0)
                lastHealthLogTime = now;
            if (now - lastHealthLogTime >= HEALTH_LOG_INTERVAL)
            {
                lastHealthLogTime = now;
                auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 now.time_since_epoch())
                                 .count();

                std::string rxInfo;
                rxInfo.reserve(128);
                rxInfo += "rx=[";
                for (size_t i = 0; i < lastRxValid.size(); ++i)
                {
                    if (i > 0)
                        rxInfo += ",";
                    if (!lastRxValid[i])
                        rxInfo += std::format("{}:-", i);
                    else
                    {
                        auto ageMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastRxTime[i]).count();
                        rxInfo += std::format("{}:{}@{}ms", i, lastRxMessageId[i], ageMs);
                    }
                }
                rxInfo += "]";

                std::string txInfo;
                txInfo.reserve(192);
                txInfo += "tx=[";
                for (size_t i = 0; i < connSendStats.size(); ++i)
                {
                    if (i > 0)
                        txInfo += ",";
                    auto &s = connSendStats[i];
                    if (!s->valid.load(std::memory_order_acquire))
                        txInfo += std::format("{}:-", i);
                    else
                    {
                        auto txAge = nowMs - s->lastTxTimeMs.load(std::memory_order_relaxed);
                        txInfo += std::format("{}:{}@{}ms/n{}/r{}/s{}",
                                              i,
                                              s->lastTxMessageId.load(std::memory_order_relaxed),
                                              txAge,
                                              s->txCount.load(std::memory_order_relaxed),
                                              s->reenqueueCount.load(std::memory_order_relaxed),
                                              s->slowSendCount.load(std::memory_order_relaxed));
                    }
                }
                txInfo += "]";

                auto netScore = getNetworkScore();
                log_info(std::format("[VC] Health: nextMsgId={} buffered={} queueDepth={} gap={}, {}, {}",
                                     reorderBuffer.nextId(),
                                     reorderBuffer.size(),
                                     sendQueue->size(),
                                     gapTimerActive ? "active" : "none",
                                     rxInfo,
                                     txInfo));
                log_info(netScore.format());
            }
        }

        if (!gotAny)
        {
            std::unique_lock<std::mutex> lock(reorderMutex);
            if (gapTimerActive)
            {
                auto remaining = reorderTimeoutMs - (std::chrono::steady_clock::now() - gapFirstSeen);
                if (remaining > std::chrono::milliseconds::zero())
                {
                    reorderCv.wait_for(lock, remaining, [&] {
                        return reorderEnqueueSeq.load(std::memory_order_acquire) > lastProcessedSeq ||
                               !reorderRunning;
                    });
                }
            }
            else
            {
                reorderCv.wait(lock, [&] {
                    return reorderEnqueueSeq.load(std::memory_order_acquire) > lastProcessedSeq || !reorderRunning;
                });
            }
        }
    }

    reorderThreadId.store(std::thread::id{}, std::memory_order_release);
    log_info("Reorder thread stopped");
}

std::vector<int> TcpVirtualChannel::getDeadSlots() const
{
    std::vector<int> dead;
    std::lock_guard<std::mutex> lock(disconnectMutex);
    for (size_t i = 0; i < connections.size(); ++i)
    {
        if (!connections[i] || !connections[i]->isConnected())
            dead.push_back(static_cast<int>(i));
    }
    return dead;
}

bool TcpVirtualChannel::replaceConnection(int slotIndex, SocketFd newFd)
{
    if (slotIndex < 0 || static_cast<size_t>(slotIndex) >= connections.size())
    {
        log_error(std::format("[VC] replaceConnection: invalid slotIndex {}", slotIndex));
        SocketClose(newFd);
        return false;
    }

    auto newConn = std::make_shared<TcpConnection>(newFd);
    auto newStats = std::make_shared<ConnSendStats>();
    auto newStatus = std::make_shared<SocketStatus>();

    // Serialize the swap with close(). If close() has already started, it has
    // set opened=false and will join the workers; installing newConn here would
    // either leak the fd or touch worker objects after they were destroyed.
    std::lock_guard<std::mutex> replaceLock(replaceMutex);
    if (!opened.load(std::memory_order_acquire))
    {
        log_info(std::format("[VC] replaceConnection: channel closing, rejecting slot {}", slotIndex));
        return false; // newConn's destructor closes newFd
    }

    // Update VC's own connections vector under disconnectMutex so getDeadSlots() and
    // disconnectCB see a consistent view of which connections are alive.
    {
        std::lock_guard<std::mutex> lock(disconnectMutex);
        if (static_cast<size_t>(slotIndex) < socketStatuses.size())
            socketStatuses[slotIndex] = newStatus;
        if (static_cast<size_t>(slotIndex) < connSendStats.size())
            connSendStats[slotIndex] = newStats;
        connections[slotIndex] = newConn;
    }

    // Propagate the new connection to the IO and send threads so they actually
    // use it. Each thread's replaceConnection() holds its own internal mutex,
    // keeping the snapshot safe for concurrent access during scoring/polling.
    if (ioThread)
        ioThread->replaceConnection(slotIndex, newConn);
    if (sendThread)
        sendThread->replaceConnection(slotIndex, newConn, newStats, newStatus);

    log_info(std::format("[VC] Replaced connection at slot {}", slotIndex));
    return true;
}

NetworkScore TcpVirtualChannel::getNetworkScore() const
{
    // Hold disconnectMutex to prevent a data race with replaceConnection(),
    // which writes connections/connSendStats/socketStatuses under the same lock.
    std::lock_guard<std::mutex> lock(disconnectMutex);

    // Sample per-connection TCP runtime info.
    // Refresh runtime info for connected sockets that haven't been sampled yet
    // (or whose last sample is stale). This is essential for resend connections
    // (indices VC_FIRST_RESEND_CONN_INDEX..VC_TCP_CONNECTIONS-1) which are
    // never scored by rateConnection() and would otherwise always report
    // valid=false → counted as dead.
    std::vector<TcpConnection::TcpConnectionRuntimeInfo> infos;
    infos.reserve(connections.size());
    for (const auto &conn : connections)
    {
        if (conn && conn->isConnected())
        {
            conn->refreshRuntimeInfoIfStale(std::chrono::milliseconds(500));
            infos.push_back(conn->getLastRuntimeInfo());
        }
        else
        {
            infos.push_back({}); // invalid/zeroed entry for dead connections
        }
    }

    return NetworkScoreCalculator::compute(infos, connSendStats, socketStatuses,
                                           sendQueue ? sendQueue->approxSize() : 0);
}

TcpVirtualChannel::TcpVirtualChannel(std::vector<SocketFd> fds, std::shared_ptr<PacketCipher> cipher_)
    : cipher(std::move(cipher_))
{
    for (auto fd : fds)
    {
        connections.emplace_back(std::make_shared<TcpConnection>(fd));
    }
    sendQueue = std::make_shared<BlockingQueue>();
    resendQueue = std::make_shared<BlockingQueue>();
    lastNotifyTime = std::chrono::steady_clock::now();
}
