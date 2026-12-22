#include "ServerConfiguration.h"
#include <cstdlib>

ServerConfiguration* ServerConfiguration::instance = nullptr;

ServerConfiguration* ServerConfiguration::getInstance() {
    if (instance == nullptr) {
        instance = new ServerConfiguration();
    }
    return instance;
}

int ServerConfiguration::getPortNumber() const {
    return portNumber;
}

void ServerConfiguration::setPortNumber(int port) {
    portNumber = port;
}

int ServerConfiguration::getUdpTargetPort() const {
    return udpTargetPort;
}

void ServerConfiguration::setUdpTargetPort(int port) {
    udpTargetPort = port;
}

const std::string& ServerConfiguration::getEncryptionKey() const {
    if (cliEncryptionKey.has_value()) {
        return cliEncryptionKey.value();
    }

    if (const char *envKey = std::getenv("TCP_UDP_ENCRYPTION_KEY"); envKey != nullptr && envKey[0] != '\0') {
        envEncryptionKey = envKey;
        return envEncryptionKey;
    }

    static const std::string empty;
    return empty;
}

void ServerConfiguration::setEncryptionKey(const std::string &key) {
    cliEncryptionKey = key;
}
