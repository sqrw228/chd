#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include "net_transport.h"

class IStreamBase {
public:
    virtual ~IStreamBase() = default;

protected:
    IStreamBase() = default;
    IStreamBase(const IStreamBase&) = default;
    IStreamBase& operator=(const IStreamBase&) = default;

public:
    virtual bool Connect() = 0;
    virtual void Shutdown() = 0;
    virtual bool IsConnected() const = 0;
    virtual int LastError() const = 0;
    virtual bool sendPacket(uint8_t* data, std::size_t size) = 0;
    virtual bool sendPacketChunks(RingPointers* data, std::size_t count) = 0;
    virtual NetTransport* transport() const = 0;
};