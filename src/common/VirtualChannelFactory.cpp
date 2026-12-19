#include "VirtualChannelFactory.h"
#include "TcpVirtualChannel.h"

VirtualChannelSp VirtualChannelFactory::create(std::vector<SocketFd> fds)
{
    return std::make_shared<TcpVirtualChannel>(fds);
}

VirtualChannelSp VirtualChannelFactory::create(std::vector<SocketFd> fds, std::shared_ptr<PacketCipher> cipher)
{
    return std::make_shared<TcpVirtualChannel>(std::move(fds), std::move(cipher));
}
