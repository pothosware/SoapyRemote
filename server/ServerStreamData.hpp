// Copyright (c) 2015-2016 Josh Blum
// SPDX-License-Identifier: BSL-1.0

#pragma once
#include "SoapyRPCSocket.hpp"
#include "ThreadPrioHelper.hpp"
#include <atomic>
#include <string>
#include <thread>
#include <vector>

class SoapyStreamEndpoint;

namespace SoapySDR
{
    class Device;
    class Stream;
}

/*!
 * Server-side stream data for client handler.
 * This class manages a recv/send endpoint,
 * and a thread to handle that endpoint.
 */
class ServerStreamData
{
public:
    ServerStreamData(void);
    ~ServerStreamData(void);

    SoapySDR::Device *device;
    SoapySDR::Stream *stream;
    int direction;
    std::string format;
    size_t chanMask;
    double priority;

    //this ID identifies the stream to the remote host
    int streamId;

    //datagram socket for stream endpoint
    SoapyRPCSocket *streamSock;

    //datagram socket for status endpoint
    SoapyRPCSocket *statusSock;

    //remote side of the stream endpoint
    SoapyStreamEndpoint *endpoint;

    //hooks to start/stop work
    void startStreamThread(void);
    void startSendThread(void);
    void startRecvThread(void);
    void startStatThread(void);
    void stopThreads(void);
    bool streamThreadRunning(void) const;
    void discardRecv(void);
    void flushStatus(void);

    //worker implementations
    void recvEndpointWork(void);
    void sendEndpointWork(void);
    void statEndpointWork(void);

private:
    void applyThreadPrio(void);

    //worker thread for this stream
    std::thread *streamThread;
    std::thread *statusThread;

    //pending TX buffer state preserved across worker restarts
    bool recvActive;
    size_t recvHandle;
    int recvFlags;
    long long recvTimeNs;
    size_t recvElemsLeft;
    std::vector<const void *> recvBuffs;

    //signal done to the thread
    std::atomic<bool> done;
    std::atomic<bool> statusSupported;
    std::atomic<bool> prioWarned;
};
