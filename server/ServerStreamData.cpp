// Copyright (c) 2015-2018 Josh Blum
// Copyright (c) 2016-2016 Bastille Networks
// SPDX-License-Identifier: BSL-1.0

#include "ServerStreamData.hpp"
#include "SoapyRemoteDefs.hpp"
#include "SoapyStreamEndpoint.hpp"
#include <SoapySDR/Device.hpp>
#include <SoapySDR/Logger.hpp>
#include <ciso646>
#include <algorithm> //min
#include <thread>
#include <vector>
#include <cassert>

template <typename T>
void incrementBuffs(std::vector<T> &buffs, size_t numElems, size_t elemSize)
{
    for (auto &buff : buffs)
    {
        buff = T(size_t(buff) + (numElems*elemSize));
    }
}

ServerStreamData::ServerStreamData(void):
    device(nullptr),
    stream(nullptr),
    direction(-1),
    chanMask(0),
    priority(0.0),
    streamId(-1),
    streamSock(nullptr),
    statusSock(nullptr),
    endpoint(nullptr),
    streamThread(nullptr),
    statusThread(nullptr),
    recvActive(false),
    recvHandle(0),
    recvFlags(0),
    recvTimeNs(0),
    recvElemsLeft(0),
    done(true),
    statusSupported(true),
    prioWarned(false)
{
    return;
}

ServerStreamData::~ServerStreamData(void)
{
    this->stopThreads();
    delete endpoint;
    delete streamSock;
    delete statusSock;
}

void ServerStreamData::startStreamThread(void)
{
    if (endpoint == nullptr or streamThread != nullptr) return;
    //receive from device means using a send endpoint
    //transmit to device means using a recv endpoint
    if (direction == SOAPY_SDR_RX) this->startSendThread();
    if (direction == SOAPY_SDR_TX) this->startRecvThread();
}

void ServerStreamData::startSendThread(void)
{
    assert(streamId != -1);
    done = false;
    streamThread = new std::thread(&ServerStreamData::sendEndpointWork, this);
}

void ServerStreamData::startRecvThread(void)
{
    assert(streamId != -1);
    done = false;
    streamThread = new std::thread(&ServerStreamData::recvEndpointWork, this);
}

void ServerStreamData::startStatThread(void)
{
    if (endpoint == nullptr or statusThread != nullptr or not statusSupported) return;
    assert(streamId != -1);
    done = false;
    statusThread = new std::thread(&ServerStreamData::statEndpointWork, this);
}

void ServerStreamData::stopThreads(void)
{
    done = true;
    if (streamThread != nullptr)
    {
        streamThread->join();
        delete streamThread;
        streamThread = nullptr;
    }
    if (statusThread != nullptr)
    {
        statusThread->join();
        delete statusThread;
        statusThread = nullptr;
    }
}

bool ServerStreamData::streamThreadRunning(void) const
{
    return streamThread != nullptr;
}

void ServerStreamData::discardRecv(void)
{
    assert(streamThread == nullptr);
    if (direction != SOAPY_SDR_TX or endpoint == nullptr) return;

    if (recvActive)
    {
        endpoint->releaseRecv(recvHandle);
        recvActive = false;
        recvElemsLeft = 0;
    }

    std::vector<const void *> buffs(endpoint->getNumChans());
    bool drainedAny = false;
    while (true)
    {
        while (endpoint->waitRecv(0))
        {
            size_t handle = 0;
            int flags = 0;
            long long timeNs = 0;
            const int ret = endpoint->acquireRecv(handle, buffs.data(), flags, timeNs);
            if (ret < 0) return;
            endpoint->releaseRecv(handle);
            drainedAny = true;
        }
        if (not drainedAny or not endpoint->waitRecv(1000)) break;
        drainedAny = false;
    }
}

void ServerStreamData::flushStatus(void)
{
    assert(streamThread == nullptr and statusThread == nullptr);
    if (endpoint == nullptr or not statusSupported) return;

    for (size_t i = 0; statusSupported and i < 64; i++)
    {
        size_t statusChanMask = 0;
        int flags = 0;
        long long timeNs = 0;
        const int ret = device->readStreamStatus(stream, statusChanMask, flags, timeNs, 0);
        if (ret == SOAPY_SDR_TIMEOUT) break;
        endpoint->writeStatus(ret, statusChanMask, flags, timeNs);
        if (ret == SOAPY_SDR_NOT_SUPPORTED)
        {
            statusSupported = false;
            break;
        }
    }
}

void ServerStreamData::applyThreadPrio(void)
{
    const auto errorMsg = setThreadPrio(priority);
    if (not errorMsg.empty() and not prioWarned.exchange(true))
    {
        SoapySDR::logf(SOAPY_SDR_WARNING,
            "Set thread priority %g failed: %s", priority, errorMsg.c_str());
    }
}

void ServerStreamData::recvEndpointWork(void)
{
    this->applyThreadPrio();
    assert(endpoint != nullptr);
    assert(endpoint->getElemSize() != 0);
    assert(endpoint->getNumChans() != 0);

    //setup worker data structures
    int ret = 0;
    const auto elemSize = endpoint->getElemSize();
    if (not recvActive) recvBuffs.resize(endpoint->getNumChans());

    //loop forever until signaled done
    //1) wait on the endpoint to become ready (unless finishing a preserved buffer)
    //2) acquire the recv buffer from the endpoint
    //3) write to the device stream from the endpoint buffer
    //4) release the buffer back to the endpoint once complete
    while (not done)
    {
        if (not recvActive)
        {
            if (not endpoint->waitRecv(SOAPY_REMOTE_SOCKET_TIMEOUT_US)) continue;
            if (done) break;
            ret = endpoint->acquireRecv(recvHandle, recvBuffs.data(), recvFlags, recvTimeNs);
            if (ret < 0)
            {
                SoapySDR::logf(SOAPY_SDR_ERROR, "Server-side receive endpoint: %s; worker quitting...", streamSock->lastErrorMsg());
                return;
            }
            recvElemsLeft = size_t(ret);
            recvActive = true;
        }

        //loop to write to device
        while (not done)
        {
            ret = device->writeStream(stream, recvBuffs.data(), recvElemsLeft, recvFlags, recvTimeNs, SOAPY_REMOTE_SOCKET_TIMEOUT_US);
            if (ret == SOAPY_SDR_TIMEOUT) continue;
            if (ret < 0)
            {
                endpoint->writeStatus(ret, chanMask, recvFlags, recvTimeNs);
                recvActive = false;
                break; //discard after error, this may have been invalid flags or time
            }
            if (recvElemsLeft < (size_t)ret)
            {
                SoapySDR_logf(SOAPY_SDR_ERROR, "Server-side receive endpoint: device->writeStream wrote more elements than requested");
                recvActive = false;
                break; //stop after error
            }
            recvElemsLeft -= size_t(ret);
            incrementBuffs(recvBuffs, size_t(ret), elemSize);
            if (recvElemsLeft == 0)
            {
                recvActive = false;
                break;
            }
            if (ret > 0) recvFlags &= ~(SOAPY_SDR_HAS_TIME); //clear time for subsequent writes
        }

        //keep the acquired buffer if stopped partway through so a resumed worker can finish it
        if (not recvActive) endpoint->releaseRecv(recvHandle);
    }
}

void ServerStreamData::sendEndpointWork(void)
{
    this->applyThreadPrio();
    assert(endpoint != nullptr);
    assert(endpoint->getElemSize() != 0);
    assert(endpoint->getNumChans() != 0);

    //setup worker data structures
    int ret = 0;
    size_t handle = 0;
    int flags = 0;
    long long timeNs = 0;
    const auto elemSize = endpoint->getElemSize();
    std::vector<void *> buffs(endpoint->getNumChans());
    const size_t mtuElems = device->getStreamMTU(stream);

    //loop forever until signaled done
    //1) waits on the endpoint to become ready
    //2) acquire the send buffer from the endpoint
    //3) read from the device stream into the endpoint buffer
    //4) release the buffer back to the endpoint (sends)
    while (not done)
    {
        if (not endpoint->waitSend(SOAPY_REMOTE_SOCKET_TIMEOUT_US)) continue;
        if (done) break;
        ret = endpoint->acquireSend(handle, buffs.data());
        if (ret < 0)
        {
            SoapySDR::logf(SOAPY_SDR_ERROR, "Server-side send endpoint: %s; worker quitting...", streamSock->lastErrorMsg());
            return;
        }

        //Read only up to MTU size with a timeout for minimal waiting.
        //In the next section we will continue the read with non-blocking.
        size_t elemsLeft = size_t(ret);
        size_t elemsRead = 0;
        bool hasResult = false;
        while (not done)
        {
            flags = 0; //flags is an in/out parameter and must be cleared for consistency
            const size_t numElems = std::min(mtuElems, elemsLeft);
            ret = device->readStream(stream, buffs.data(), numElems, flags, timeNs, SOAPY_REMOTE_SOCKET_TIMEOUT_US);
            if (ret == SOAPY_SDR_TIMEOUT) continue;
            hasResult = true;
            if (ret < 0)
            {
                //ret will be propagated to remote endpoint
                break;
            }
            elemsLeft -= ret;
            elemsRead += ret;
            incrementBuffs(buffs, ret, elemSize);
            break;
        }

        //stopped before any samples or error were read: return the buffer unsent
        if (not hasResult)
        {
            endpoint->releaseSend(handle);
            break;
        }

        //fill remaining buffer with no timeout
        //This is a latency optimization to forward to the host ASAP,
        //but to use the full bandwidth when more data is available.
        //Do not allow this optimization when end of burst or single packet mode to preserve boundaries
        static const int trailingFlags(SOAPY_SDR_END_BURST | SOAPY_SDR_ONE_PACKET | SOAPY_SDR_END_ABRUPT);
        if (not done and elemsRead != 0 and elemsLeft != 0 and (flags & trailingFlags) == 0)
        {
            int flags1 = 0;
            long long timeNs1 = 0;
            ret = device->readStream(stream, buffs.data(), elemsLeft, flags1, timeNs1, 0);
            if (ret == SOAPY_SDR_TIMEOUT) ret = 0; //timeouts OK
            if (ret > 0)
            {
                elemsLeft -= ret;
                elemsRead += ret;
            }

            //include trailing flags that come from the second read
            flags |= (flags1 & trailingFlags);
        }

        //release the buffer with flags and time from the first read
        //if any read call returned an error, forward the error instead
        endpoint->releaseSend(handle, (ret < 0)?ret:elemsRead, flags, timeNs);
    }
}

void ServerStreamData::statEndpointWork(void)
{
    assert(endpoint != nullptr);

    int ret = 0;
    size_t statusChanMask = 0;
    int flags = 0;
    long long timeNs = 0;

    while (not done)
    {
        ret = device->readStreamStatus(stream, statusChanMask, flags, timeNs, SOAPY_REMOTE_STATUS_TIMEOUT_US);
        if (ret == SOAPY_SDR_TIMEOUT) continue;
        endpoint->writeStatus(ret, statusChanMask, flags, timeNs);

        //exit the thread if stream status is not supported
        //but only after reporting this to the local endpoint
        if (ret == SOAPY_SDR_NOT_SUPPORTED)
        {
            statusSupported = false;
            return;
        }
    }
}
