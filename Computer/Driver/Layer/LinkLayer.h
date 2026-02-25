#ifndef _COMPUTER_DRIVER_LAYER_LINK_LAYER_H_
#define _COMPUTER_DRIVER_LAYER_LINK_LAYER_H_

#include "DataType.h"
#include "../../../DataStructures/CircularQueue.h"
#include "../../../DataStructures/DataBuffer.h"
#include "../../../DataStructures/MACAddress.h"
#include "../../../General/Timer.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <queue>
#include <mutex>
#include <thread>

class Configuration;
class NetworkDriver;

class LinkLayer
{
private:
    struct SendState
    {
        NumberSequence ack_expected = 0;
        NumberSequence next_frame_to_send = 0;
        size_t n_buffered = 0;
        std::map<NumberSequence, Frame> out_buf;
        std::map<NumberSequence, size_t> timers;
    };

    struct ReceiveState
    {
        NumberSequence frame_expected = 0;
        std::map<NumberSequence, Frame> in_buf;
        std::map<NumberSequence, bool> arrived;
        bool nak_sent = false;
    };

    enum class EventType
    {
        INVALID, // Un evenement invalide
        ACK_TIMEOUT, // On doit envoyer un ack, parce qu'on n'a pas fait de piggybacking
        SEND_TIMEOUT, // On n'a pas recu de reponse du receveur, on doit reenvoyer la trame
        ACK_RECEIVED, // On a recu un ACK
        NAK_RECEIVED, // On a recu un NAK
        SEND_ACK_REQUEST, // On doit envoyer ce ACK
        SEND_NAK_REQUEST, // On doit envoyer ce NAK
        STOP_ACK_TIMER_REQUEST, // On veut arreter les timers de ACK pour une adresse particuliere
    };

    struct Event
    {
        EventType Type = EventType::INVALID;
        size_t Number = 0;
        size_t TimerID = 0;
        MACAddress Address;
        NumberSequence Next = 0;

        static Event Invalid()
        {
            return Event();
        }
    };

    NetworkDriver* m_driver;
    std::unique_ptr<Timer> m_timers;

    MACAddress m_address;

    NumberSequence m_maximumSequence;
    NumberSequence m_maximumBufferedFrameCount;
    
    std::chrono::milliseconds m_transmissionTimeout;
    std::chrono::milliseconds m_ackTimeout;
    std::queue<Event> m_receivingEventQueue;
    std::queue<Event> m_sendingEventQueue;

    CircularQueue m_sendingQueue;
    CircularQueue m_receivingQueue;

    std::atomic<bool> m_executeReceiving;
    std::atomic<bool> m_executeSending;

    std::mutex m_mutex;
    std::mutex m_receiveEventMutex;
    std::mutex m_sendEventMutex;
    std::mutex m_timeoutMapMutex;
    std::mutex m_ackTimerMutex2;
    std::mutex m_stateMutex;

    std::map<MACAddress, SendState> m_sendStates;
    std::map<MACAddress, ReceiveState> m_recvStates;
    std::map<size_t, MACAddress> m_timeoutDestByTimer;
    std::map<MACAddress, size_t> m_ackTimers;

    std::thread m_senderThread;
    std::thread m_receiverThread;

    void receiverCallback();
    void senderCallback();

    bool canSendData(const Frame& data) const;
    bool between(NumberSequence value, NumberSequence first, NumberSequence last) const;

    void sendAck(const MACAddress& to, NumberSequence ackNumber);
    void sendNak(const MACAddress& to, NumberSequence nakNumber);
    bool sendFrame(const Frame& frame);

    void notifyNAK(const Frame& frame);
    void notifyACK(const Frame& frame, NumberSequence piggybackAck);

    void transmissionTimeout(size_t timerID, NumberSequence numberData);
    void ackTimeout(size_t timerID, NumberSequence numberData);

    size_t startAckTimer(size_t existingTimerID, NumberSequence ackNumber);
    void stopAckTimer(size_t timerID);
    void notifyStopAckTimers(const MACAddress& to);

    size_t startTimeoutTimer(NumberSequence number);

    Event getNextSendingEvent();
    Event getNextReceivingEvent();

    MACAddress arp(const Packet& p) const; // Retourne la MACAddress de destination du packet
    bool canReceiveDataFromPhysicalLayer(const Frame& data) const;

public:
    LinkLayer(NetworkDriver* driver, const Configuration& config);
    ~LinkLayer();

    const MACAddress& getMACAddress() const;

    void start();
    void stop();

    bool dataReady() const;
    Frame getNextData();

    bool dataReceived() const;
    void receiveData(Frame data);

};

#endif //_COMPUTER_DRIVER_LAYER_LINK_LAYER_H_
