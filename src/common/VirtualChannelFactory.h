#pragma once
#include <memory>
#include <vector>
#include "VirtualChannel.h"
#include "Socket.h"

class PacketCipher;

class VirtualChannelFactory
{

  public:
    VirtualChannelFactory() = default;
    ~VirtualChannelFactory() = default;

    // Method to create a new virtual channel
    static VirtualChannelSp create(std::vector<SocketFd> fds);
    static VirtualChannelSp create(std::vector<SocketFd> fds, std::shared_ptr<PacketCipher> cipher);
};
