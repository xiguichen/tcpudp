#ifndef CONFIGURATION_H
#define CONFIGURATION_H

#include <optional>
#include <string>

class ServerConfiguration
{
  private:
    static ServerConfiguration *instance;

    ServerConfiguration() = default;

    int portNumber = 7001;
    int udpTargetPort = 7001;
    std::optional<std::string> cliEncryptionKey;
    mutable std::string envEncryptionKey;

  public:
    static ServerConfiguration *getInstance();
    int getPortNumber() const;
    void setPortNumber(int port);
    int getUdpTargetPort() const;
    void setUdpTargetPort(int port);
    const std::string &getEncryptionKey() const;
    void setEncryptionKey(const std::string &key);
};

#endif // CONFIGURATION_H
