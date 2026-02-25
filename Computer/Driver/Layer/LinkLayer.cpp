#include "LinkLayer.h"
#include "../NetworkDriver.h"

#include "../../../General/Configuration.h"
#include "../../../General/Logger.h"

#include <iostream>
#include <functional>
#include <map>




struct SendState
{
    NumberSequence ack_expected = 0;        // oldest unACKed frame
    NumberSequence next_frame_to_send = 0;  // next seq to use
    size_t n_buffered = 0;                 // how many outstanding frames

    // For each outstanding DATA seq: keep a copy for retransmission + its timer id
    std::map<NumberSequence, Frame> out_buf;
    std::map<NumberSequence, size_t> timers;
};

struct ReceiveState
{
    NumberSequence frame_expected = 0;  // next in-order seq to deliver upward

    // Buffer received frames in the receiver window
    std::map<NumberSequence, Frame> in_buf;
    std::map<NumberSequence, bool> arrived;

    bool nak_sent = false; // avoid repeated NAK storms
};

// ===== TP2: Selective Repeat state (per peer) =====

static std::mutex g_timeoutMapMutex;
static std::map<size_t, MACAddress> g_timeoutDestByTimer;

// ===== TP2 shared state (accessible by both threads) =====
static std::mutex g_stateMutex;
static std::map<MACAddress, SendState> g_sendStates;
static std::map<MACAddress, ReceiveState> g_recvStates;
static std::mutex g_ackTimerMutex;
static std::map<MACAddress, size_t> g_ackTimers;

LinkLayer::LinkLayer(NetworkDriver* driver, const Configuration& config)
    : m_driver(driver)
    , m_address(config)
    , m_receivingQueue(config.get(Configuration::LINK_LAYER_RECEIVING_BUFFER_SIZE))
    , m_sendingQueue(config.get(Configuration::LINK_LAYER_SENDING_BUFFER_SIZE))
    , m_maximumBufferedFrameCount(config.get(Configuration::LINK_LAYER_MAXIMUM_BUFFERED_FRAME))
    , m_transmissionTimeout(config.get(Configuration::LINK_LAYER_TIMEOUT))
    , m_executeReceiving(false)
    , m_executeSending(false)
{
    m_maximumSequence = m_maximumBufferedFrameCount * 2 - 1;
    m_ackTimeout = m_transmissionTimeout / 4;
    m_timers = std::make_unique<Timer>();
}

LinkLayer::~LinkLayer()
{
    stop();
    m_driver = nullptr;
}

const MACAddress& LinkLayer::getMACAddress() const
{
    return m_address;
}

// Demarre les fils d'execution pour l'envoi et la reception des trames
void LinkLayer::start()
{
    stop();

    m_timers->start();

    m_executeReceiving = true;
    m_receiverThread = std::thread(&LinkLayer::receiverCallback, this);

    m_executeSending = true;
    m_senderThread = std::thread(&LinkLayer::senderCallback, this);
}

// Arrete les fils d'execution pour l'envoi et la reception des trames
void LinkLayer::stop()
{
    m_timers->stop();

    m_executeReceiving = false;
    if (m_receiverThread.joinable())
    {
        m_receiverThread.join();
    }

    m_executeSending = false;
    if (m_senderThread.joinable())
    {
        m_senderThread.join();
    }
}

// Indique vrai si on peut envoyer des donnees dans le buffer de sortie, faux si le buffer est plein
bool LinkLayer::canSendData(const Frame& data) const
{
    return m_sendingQueue.canWrite<Frame>(data);
}

// Indique vrai si des donnees sont disponibles dans le buffer d'entree, faux s'il n'y a rien
bool LinkLayer::dataReceived() const
{
    return m_receivingQueue.canRead<Frame>();
}

// Indique vrai s'il y a des donnees dans le buffer de sortie
bool LinkLayer::dataReady() const
{
    return m_sendingQueue.canRead<Frame>();
}

// Recupere la prochaine donnee du buffer de sortie
Frame LinkLayer::getNextData()
{
    return m_sendingQueue.pop<Frame>();
}

// Envoit une trame dans le buffer de sortie
// Cette fonction retourne faux si la trame n'a pas ete envoyee. Ce cas arrive seulement si le programme veut se terminer.
// Fait de l'attente active jusqu'a ce qu'il puisse envoyer la trame sinon.
bool LinkLayer::sendFrame(const Frame& frame)
{
    while (m_executeSending)
    {
        if (canSendData(frame))
        {
            //Logger log(std::cout);
            //if (frame.Size == FrameType::NAK)
            //{
            //    log << frame.Source << " : Sending NAK  to " << frame.Destination << " : " << frame.Ack << std::endl;
            //}
            //else if (frame.Size == FrameType::ACK)
            //{
            //    log << frame.Source << " : Sending ACK  to " << frame.Destination << " : " << frame.Ack << std::endl;
            //}
            //else
            //{
            //    log << frame.Source << " : Sending DATA to " << frame.Destination << " : " << frame.NumberSeq << std::endl;
            //}
            m_sendingQueue.push(frame);
            return true;
        }
    }
    return false;
}

// Recupere le prochain evenement de communication a gerer pour l'envoi de donnees
LinkLayer::Event LinkLayer::getNextSendingEvent()
{
    std::lock_guard<std::mutex> lock(m_sendEventMutex);
    if (m_sendingEventQueue.size() > 0)
    {
        Event ev = m_sendingEventQueue.front();
        m_sendingEventQueue.pop();
        return ev;
    }
    return Event::Invalid();
}

// Recupere le prochain evenement de communication a gerer pour la reception de donnees
LinkLayer::Event LinkLayer::getNextReceivingEvent()
{
    std::lock_guard<std::mutex> lock(m_receiveEventMutex);
    if (m_receivingEventQueue.size() > 0)
    {
        Event ev = m_receivingEventQueue.front();
        m_receivingEventQueue.pop();
        return ev;
    }
    return Event::Invalid();
}

// Indique si la valeur est comprise entre first et last de facon circulaire
bool LinkLayer::between(NumberSequence value, NumberSequence first, NumberSequence last) const
{
    // Value is between first and last, circular style
    return ((first <= value) && (value < last)) || ((last < first) && (first <= value)) || ((value < last) && (last < first));
}

// Envoit un evenement de communication pour indiquer a l'envoi d'envoyer un ACK
// L'evenement contiendra l'adresse a qui il faut envoyer un ACK et le numero du ACK
void LinkLayer::sendAck(const MACAddress& to, NumberSequence ackNumber)
{
    Event ev = Event::Invalid();
    ev.Type = EventType::SEND_ACK_REQUEST;
    ev.Number = ackNumber;
    ev.Address = to;
    std::lock_guard<std::mutex> lock(m_sendEventMutex);
    m_sendingEventQueue.push(ev);
}

// Envoit un evenement de communication pour indiquer a l'envoi d'envoyer un NAK
// L'evenement contiendra l'adresse a qui il faut envoyer un ACK et le numero du NAK
void LinkLayer::sendNak(const MACAddress& to, NumberSequence nakNumber)
{
    Event ev = Event::Invalid();
    ev.Type = EventType::SEND_NAK_REQUEST;
    ev.Number = nakNumber;
    ev.Address = to;
    std::lock_guard<std::mutex> lock(m_sendEventMutex);
    m_sendingEventQueue.push(ev);
}

// Envoit un evenement de communication pour indiquer a l'envoi qu'on a recu une trame avec potentiellement un ACK (piggybacking)
// L'evenement contiendra l'adresse d'ou provient l'information, le numero du ACK et le prochain ACK qu'on devrait nous-meme envoyer (pour le piggybacking)
void LinkLayer::notifyACK(const Frame& frame, NumberSequence piggybackAck)
{
    Event ev = Event::Invalid();
    ev.Type = EventType::ACK_RECEIVED;
    ev.Number = frame.Ack;
    ev.Address = frame.Source;
    ev.Next = piggybackAck;
    std::lock_guard<std::mutex> lock(m_sendEventMutex);
    m_sendingEventQueue.push(ev);
}

// Envoit un evenement de communication pour indiquer a l'envoi qu'on a recu un NAK
// L'evenement contiendra l'adresse d'ou provient l'information et le numero du NAK
void LinkLayer::notifyNAK(const Frame& frame)
{
    Event ev = Event::Invalid();
    ev.Type = EventType::NAK_RECEIVED;
    ev.Number = frame.Ack;
    ev.Address = frame.Source;
    std::lock_guard<std::mutex> lock(m_sendEventMutex);
    m_sendingEventQueue.push(ev);
}

// Envoit un evenement de communication pour indiquer au recepteur qu'on a atteint un timeout pour un ACK
// L'evenement contiendra le numero du Timer qui est arrive a echeance et le numero de la trame associe au Timer
void LinkLayer::ackTimeout(size_t timerID, NumberSequence numberData)
{
    Event ev;
    ev.Type = EventType::ACK_TIMEOUT;
    ev.Number = numberData;
    ev.TimerID = timerID;

    // Find which peer this timer belongs to
    {
        std::lock_guard<std::mutex> lk(g_ackTimerMutex);
        for (auto& kv : g_ackTimers)
        {
            if (kv.second == timerID)
            {
                ev.Address = kv.first;
                break;
            }
        }
    }

    {
        std::lock_guard<std::mutex> guard(m_receiveEventMutex);
        m_receivingEventQueue.push(ev);
    }
}


// Envoit un evenement de communication pour indiquer a l'envoi qu'on n'a aps recu de reponse a un envoit et qu'il faut reenvoyer la trame
// L'evenement contiendra le numero de la trame et le numero du Timer qui est arrive a echeance
void LinkLayer::transmissionTimeout(size_t timerID, NumberSequence numberData)
{
    Event ev;
    ev.Type = EventType::SEND_TIMEOUT;
    ev.Number = numberData;
    ev.TimerID = timerID;

    {
       std::lock_guard<std::mutex> lk(g_timeoutMapMutex);
        auto it = g_timeoutDestByTimer.find(timerID);
        if (it != g_timeoutDestByTimer.end()){
            ev.Address = it->second;
            g_timeoutDestByTimer.erase(it);   // termination fix
        }
    }

    {
        std::lock_guard<std::mutex> guard(m_sendEventMutex);
        m_sendingEventQueue.push(ev);
    }
}


// Demarre un nouveau Timer d'attente pour l'envoi a nouveau d'une trame
// La methode retourne le numero du Timer qui vient d'etre demarre. Cette valeur doit etre garder pour pouvoir retrouver quel evenement y sera associe lorsque
// le timer arrivera a echeance
size_t LinkLayer::startTimeoutTimer(NumberSequence numberData)
{
    return m_timers->addTimer(m_transmissionTimeout, std::bind(&LinkLayer::transmissionTimeout, this, std::placeholders::_1, std::placeholders::_2), numberData);
}

// Demarre un nouveau Timer pour l'envoi d'un ACK, pour garantir un niveau de service minimal dans une communication unidirectionnelle
// Retourne le numero du Timer qui vient d'etre demarre. La methode prend en parametre le numero actuel du Timer de ACK afin de le redemarrer s'il existe encore
size_t LinkLayer::startAckTimer(size_t existingTimerID, NumberSequence ackNumber)
{
    if (!m_timers->restartTimer(existingTimerID, ackNumber))
    {
        return m_timers->addTimer(m_ackTimeout, std::bind(&LinkLayer::ackTimeout, this, std::placeholders::_1, std::placeholders::_2), ackNumber);
    }
    return existingTimerID;
}

// Envoit un evenement de communication pour indiquer a la fonction de reception qu'une ACK vient d'etre envoyer (en piggybacking) et 
// qu'on n'a pas besoin d'envoyer le ACK en attente
void LinkLayer::notifyStopAckTimers(const MACAddress& to)
{
    Event ev;
    ev.Type = EventType::STOP_ACK_TIMER_REQUEST;
    ev.Address = to;
    std::lock_guard<std::mutex> guard(m_receiveEventMutex);
    m_receivingEventQueue.push(ev);
}

// Arrete le Timer de ACK avec le TimerID specifie
void LinkLayer::stopAckTimer(size_t timerID)
{
    m_timers->removeTimer(timerID);
}

// Indique s'il y a assez de place dans le buffer de reception pour recevoir des donnees de la couche physique
bool LinkLayer::canReceiveDataFromPhysicalLayer(const Frame& data) const
{
    return m_receivingQueue.canWrite<Frame>(data);
}

// Recoit des donnees de la couche physique
void LinkLayer::receiveData(Frame data)
{
    // Si la couche est pleine, la trame est perdue. Elle devra etre envoye a nouveau par l'emetteur
    if (canReceiveDataFromPhysicalLayer(data))
    {
        // Est-ce que la trame re�ue est pour nous?
        if (data.Destination == m_address || data.Destination.isMulticast())
        {
            m_receivingQueue.push(data);
        }
    }
}

// Fonction qui retourne l'adresse MAC du destinataire d'un packet particulier de la couche Reseau.
// Dans la realite, cette fonction ferait un lookup dans une table a partir des adresses IP pour recupere les addresse MAC.
// Ici, on utilise directement seulement les adresse MAC.
MACAddress LinkLayer::arp(const Packet& packet) const
{
    return packet.Destination;
}

// Fonction qui fait l'envoi des trames et qui gere la fenetre d'envoi
void LinkLayer::senderCallback()
{
    // � faire TP2
    // Remplacer le code suivant qui ne fait qu'envoyer les trames dans l'ordre re�u sans validation
    // afin d'ex�cuter le protocole � fen�tre demand� dans l'�nonc�.
    
    // Passtrough à remplacer (TP2)

    // TP2 state (per destination)

    // Passtrough à remplacer (TP2) — still sending sequentially for now
    NumberSequence nextID = 0;

    while (m_executeSending)
    {
        // TP2: process control events (ACK/NAK/timeout), but do nothing yet
        {
            Event ev = getNextSendingEvent();

            if (ev.Type == EventType::ACK_RECEIVED){
                // TODO TP2: will slide the sending window later
                SendState& ss = g_sendStates[ev.Address];
                NumberSequence ack = (NumberSequence)ev.Number;

                // Slide window: acknowledge frames from ack_expected up to ack (inclusive), circular
                while (ss.n_buffered > 0 && between(ss.ack_expected, ss.ack_expected, (ack + 1) % (m_maximumSequence + 1))){
                    NumberSequence seq = ss.ack_expected;

                    // Stop timer if present
                    auto itT = ss.timers.find(seq);
                    if (itT != ss.timers.end()){
                        m_timers->removeTimer(itT->second);
                        std::lock_guard<std::mutex> lk(g_timeoutMapMutex);
                        g_timeoutDestByTimer.erase(itT->second);
                        ss.timers.erase(itT);
                    }

                    // Remove stored frame
                    ss.out_buf.erase(seq);

                    // Move window forward
                    ss.ack_expected = (ss.ack_expected + 1) % (m_maximumSequence + 1);
                    ss.n_buffered--;

                    // Stop once we have acknowledged up to ack
                    if (seq == ack) break;
                }
            }
            else if (ev.Type == EventType::NAK_RECEIVED){
                // TODO TP2: will retransmit requested frame 
                // Logger(std::cout) << "NAK received from " << ev.Address << " : " << ev.Number << std::endl;
                Logger(std::cout) << "[TP2] NAK from " << ev.Address << " for seq " << ev.Number << std::endl;
                SendState& ss = g_sendStates[ev.Address];
                NumberSequence seq = (NumberSequence)ev.Number;

                auto itF = ss.out_buf.find(seq);
                if (itF != ss.out_buf.end()){
                    // Retransmit requested frame
                    if (!sendFrame(itF->second)){
                        return;
                    }

                    // Restart timer for that seq
                    auto itT = ss.timers.find(seq);
                    if (itT != ss.timers.end()){
                        m_timers->removeTimer(itT->second);{
                            std::lock_guard<std::mutex> lk(g_timeoutMapMutex);
                            g_timeoutDestByTimer.erase(itT->second);
                        }
                    }

                    size_t tid = startTimeoutTimer(seq);
                    ss.timers[seq] = tid;{
                        std::lock_guard<std::mutex> lk(g_timeoutMapMutex);
                        g_timeoutDestByTimer[tid] = itF->second.Destination;
                    }
                }
            }
            else if (ev.Type == EventType::SEND_TIMEOUT){
                // TODO TP2: will retransmit on timeout later 
                // Logger(std::cout) << "TIMEOUT for seq " << ev.Number << std::endl;
                Logger(std::cout) << "[TP2] TIMEOUT to " << ev.Address << " for seq " << ev.Number << std::endl;
                NumberSequence seq = (NumberSequence)ev.Number;
                SendState& ss = g_sendStates[ev.Address];

                auto itF = ss.out_buf.find(seq);
                if (itF != ss.out_buf.end()){
                    // Resend the frame
                    if (!sendFrame(itF->second)){
                        return;
                    }
                    // Restart timer
                    auto itT = ss.timers.find(seq);
                    if (itT != ss.timers.end()){
                        m_timers->removeTimer(itT->second);{
                            std::lock_guard<std::mutex> lk(g_timeoutMapMutex);
                            g_timeoutDestByTimer.erase(itT->second);
                        }
                    }
                    size_t tid = startTimeoutTimer(seq);
                    ss.timers[seq] = tid;
                    std::lock_guard<std::mutex> lk(g_timeoutMapMutex);
                    g_timeoutDestByTimer[tid] = itF->second.Destination;
                }
            }
            else if (ev.Type == EventType::SEND_ACK_REQUEST){
                // TODO TP2: will send ACK-only frames later (from receiver side)
                 Frame ack;
                    ack.Source = m_address;
                    ack.Destination = ev.Address;
                    ack.Ack = (NumberSequence)ev.Number;
                    ack.Size = (uint16_t)FrameType::ACK;

                    if (!sendFrame(ack)){
                        return;
                    }

                    // We just sent an ACK in its own frame, so no pending ACK timer to stop here.
            }
            else if (ev.Type == EventType::SEND_NAK_REQUEST){
                // TODO TP2: will send NAK-only frames later (from receiver side)
                Frame nak;
                nak.Source = m_address;
                nak.Destination = ev.Address;
                nak.Ack = (NumberSequence)ev.Number;
                nak.Size = (uint16_t)FrameType::NAK;

                if (!sendFrame(nak)){
                    return;
                }
            }
        }

        // Est-ce qu'on doit envoyer des donnees
        if (m_driver->getNetworkLayer().dataReady()){
            // Peek strategy is not available; so we will:
            // 1) pop one packet
            // 2) if window is full for its destination, we immediately push it back into a small local backlog
            // This prevents losing the packet.

            static std::queue<Packet> localBacklog;

            Packet packet;
            if (!localBacklog.empty()){
                packet = localBacklog.front();
                localBacklog.pop();
            }
            else{
                packet = m_driver->getNetworkLayer().getNextData();
            }

            MACAddress dest = arp(packet);
            SendState& ss = g_sendStates[dest];
            if (ss.n_buffered < (size_t)m_maximumBufferedFrameCount){
                Frame frame;
                frame.Destination = dest;
                frame.Source = m_address;
                frame.NumberSeq = ss.next_frame_to_send;
                frame.Data = Buffering::pack<Packet>(packet);
                frame.Size = (uint16_t)frame.Data.size();

                // Piggyback our ACK for frames coming from 'dest'
                NumberSequence mod = (m_maximumSequence + 1);
                ReceiveState& rs = g_recvStates[dest];
                frame.Ack = (rs.frame_expected + mod - 1) % mod;

                // We are piggybacking an ACK now; cancel any pending ACK-only timer for this dest
                notifyStopAckTimers(dest);

                if (!sendFrame(frame)){
                    return;
                }

                ss.out_buf[frame.NumberSeq] = frame;

                size_t tid = startTimeoutTimer(frame.NumberSeq);
                ss.timers[frame.NumberSeq] = tid;
                std::lock_guard<std::mutex> lk(g_timeoutMapMutex);
                g_timeoutDestByTimer[tid] = dest;

                ss.next_frame_to_send = (ss.next_frame_to_send + 1) % (m_maximumSequence + 1);
                ss.n_buffered++;
            }
            else{
                // Window full: keep packet for later
                localBacklog.push(packet);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
    }
}

// Fonction qui s'occupe de la reception des trames
void LinkLayer::receiverCallback()
{
    // � faire TP2
    // Remplacer le code suivant qui ne fait que recevoir les trames dans l'ordre re�u sans validation
    // afin d'ex�cuter le protocole � fen�tre demand� dans l'�nonc�.
    
    // Passtrough � remplacer (TP2)

    // TP2 state (per source)

    while (m_executeReceiving)
    {        
        // Handle receiver-side events (ACK timer + stop requests)
        {
            Event ev = getNextReceivingEvent();

            if (ev.Type == EventType::ACK_TIMEOUT)
            {
                // Send ACK-only now
                sendAck(ev.Address, (NumberSequence)ev.Number);

                // Mark timer as no longer pending
                {
                    std::lock_guard<std::mutex> lk(g_ackTimerMutex);
                    g_ackTimers[ev.Address] = 0;
                }
            }
            else if (ev.Type == EventType::STOP_ACK_TIMER_REQUEST)
            {
                // Stop the delayed ACK timer for this peer (because we piggybacked)
                size_t tid = 0;
                {
                    std::lock_guard<std::mutex> lk(g_ackTimerMutex);
                    auto it = g_ackTimers.find(ev.Address);
                    if (it != g_ackTimers.end())
                    {
                        tid = it->second;
                        it->second = 0;
                    }
                }
                if (tid != 0)
                {
                    stopAckTimer(tid);
                }
            }
        }
        if (m_receivingQueue.canRead<Frame>()){
            Frame frame = m_receivingQueue.pop<Frame>();

            // 1) Control frames: ACK / NAK
            if (frame.Size == (uint16_t)FrameType::ACK){
                // For now piggyback value is irrelevant (we are not implementing piggybacking yet)
                notifyACK(frame, 0);
                continue;
            }
            if (frame.Size == (uint16_t)FrameType::NAK){
                notifyNAK(frame);
                continue;
            }
            // 2) Data frame
            // Piggyback ACK (Protocol 6)
            // Even DATA frames may contain an ACK for our sent frames
            notifyACK(frame, 0);
            ReceiveState& rs = g_recvStates[frame.Source];

            NumberSequence seq = frame.NumberSeq;
            NumberSequence win = m_maximumBufferedFrameCount;
            NumberSequence mod = (m_maximumSequence + 1);

            // Receiver window: [frame_expected, frame_expected + win)
            NumberSequence too_far = (rs.frame_expected + win) % mod;
            // If seq is within receiver window (circular)
            if (between(seq, rs.frame_expected, too_far)){
                // If not already arrived, buffer it
                if (rs.arrived.find(seq) == rs.arrived.end() || rs.arrived[seq] == false){
                    rs.arrived[seq] = true;
                    rs.in_buf[seq] = frame;
                }

                // If it's not the one we expected, request the missing one once
                if (seq != rs.frame_expected && !rs.nak_sent){
                    sendNak(frame.Source, rs.frame_expected);
                    rs.nak_sent = true;
                }

                // Deliver all consecutive buffered frames starting at frame_expected
                while (rs.arrived.find(rs.frame_expected) != rs.arrived.end() && rs.arrived[rs.frame_expected]){
                    Frame f = rs.in_buf[rs.frame_expected];

                    m_driver->getNetworkLayer().receiveData(Buffering::unpack<Packet>(f.Data));

                    rs.arrived[rs.frame_expected] = false;
                    rs.in_buf.erase(rs.frame_expected);

                    rs.frame_expected = (rs.frame_expected + 1) % mod;
                    rs.nak_sent = false;
                }
            }
            else{
            // Out of window or duplicate far outside: ignore (but still ACK last in-order)
            }
            // ACK last correctly received in-order frame
            NumberSequence ackNum = (rs.frame_expected + mod - 1) % mod;
            // Start/restart delayed ACK timer for this peer (in case we don't piggyback soon)
            std::lock_guard<std::mutex> lk(g_ackTimerMutex);
            g_ackTimers[frame.Source] = startAckTimer(g_ackTimers[frame.Source], ackNum);
        }
    }
}

