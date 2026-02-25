#include "LinkLayerLow.h"

#include "LinkLayer.h"
#include "../NetworkDriver.h"
#include "../../../DataStructures/DataBuffer.h"
#include "../../../General/Configuration.h"
#include "../../../General/Logger.h"
#include <array>


#include <iostream>

std::unique_ptr<DataEncoderDecoder> DataEncoderDecoder::CreateEncoderDecoder(const Configuration& config)
{
    int encoderDecoderConfig = config.get(Configuration::LINK_LAYER_LOW_DATA_ENCODER_DECODER);
    if (encoderDecoderConfig == 1)
    {
        return std::make_unique<HammingDataEncoderDecoder>();
    }
    else if (encoderDecoderConfig == 2)
    {
        return std::make_unique<CRCDataEncoderDecoder>();
    }
    else
    {
        return std::make_unique<PassthroughDataEncoderDecoder>();
    }
}


DynamicDataBuffer PassthroughDataEncoderDecoder::encode(const DynamicDataBuffer& data) const
{
    return data;
}

std::pair<bool, DynamicDataBuffer> PassthroughDataEncoderDecoder::decode(const DynamicDataBuffer& data) const
{
    return std::pair<bool, DynamicDataBuffer>(true, data);
}


//===================================================================
// Hamming Encoder decoder implementation
//===================================================================
HammingDataEncoderDecoder::HammingDataEncoderDecoder()
{
    // faire TP1 (si Hamming demand)
}

HammingDataEncoderDecoder::~HammingDataEncoderDecoder()
{
    // faire TP1 (si Hamming demand)
}

DynamicDataBuffer HammingDataEncoderDecoder::encode(const DynamicDataBuffer& data) const
{
    // faire TP1 (si Hamming demand)
    return data;
}

std::pair<bool, DynamicDataBuffer> HammingDataEncoderDecoder::decode(const DynamicDataBuffer& data) const
{
    // � faire TP1 (si Hamming demand�)
    return std::pair<bool, DynamicDataBuffer>(true, data);
}



//===================================================================
// CRC Encoder decoder implementation
//===================================================================

// Table de lookup CRC32 (256 entrées) utilisée pour accélérer le calcul.
static std::array<uint32_t, 256> table;
// Flag pour éviter de régénérer la table à chaque instance du codeur/décodeur.
static bool tableReady = false;

CRCDataEncoderDecoder::CRCDataEncoderDecoder()
{
    // TP1 : initialisation paresseuse (lazy init) de la table CRC.
    if (!tableReady)
    {
        generate_table();
        tableReady = true;
    }
}

CRCDataEncoderDecoder::~CRCDataEncoderDecoder()
{
    // � faire TP1 (si CRC demand�)
    // Rien à libérer : la table est statique et gérée automatiquement.
}

// Génère la table de recherche au démarrage
void CRCDataEncoderDecoder::generate_table() {
    uint32_t polynomial = 0xEDB88320;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++) {
            if (c & 1) {
                c = polynomial ^ (c >> 1);
            } else {
                c >>= 1;
            }
        }
        table[i] = c;
    }
}

//calcule le CRC32 sur un buffer (initialisation et inversion finale standard CRC32).
uint32_t CRCDataEncoderDecoder::crc32(const uint8_t *data, size_t size)
{
    uint32_t crc = 0xFFFFFFFF; // Valeur initiale
    for (size_t i = 0; i < size; i++) {
        // On utilise l'octet courant pour indexer la table
        crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFF; // Inversion finale
}

DynamicDataBuffer CRCDataEncoderDecoder::encode(const DynamicDataBuffer& data) const
{
    // calcule le CRC sur les données originales.
    uint32_t crc = CRCDataEncoderDecoder::crc32(data.data(), data.size());

    // crée un buffer "données + 4 octets CRC" (CRC ajouté en fin de trame).
    DynamicDataBuffer dataCrc32 = DynamicDataBuffer(data.size() + sizeof(crc), data.data());

    //écrit le CRC en Big-Endian (MSB -> LSB) à la fin du buffer.
    dataCrc32[data.size() + 0] = (crc >> 24) & 0xFF;
    dataCrc32[data.size() + 1] = (crc >> 16) & 0xFF;
    dataCrc32[data.size() + 2] = (crc >> 8) & 0xFF;
    dataCrc32[data.size() + 3] = crc & 0xFF;
    return dataCrc32;
}

std::pair<bool, DynamicDataBuffer> CRCDataEncoderDecoder::decode(const DynamicDataBuffer& data) const
{
    // faire TP1 (si CRC demande)
    // Verifier qu'on a au moins 4 octets pour le CRC
    if (data.size() < sizeof(uint32_t)) {
        return {false, DynamicDataBuffer()};
    }

     // longueur des données utiles (sans les 4 octets de CRC en fin).
    size_t dataLength = data.size() - sizeof(uint32_t);
    // recalcule le CRC sur la partie "données" (sans le CRC transmis).
    uint32_t computedCrc32 = crc32(data.data(), dataLength);

    // extrait le crc32 du data bufffer passé en entréee
    const uint8_t* crcPtr = data.data() + dataLength;
    uint32_t dataCrc32 =
        (static_cast<uint32_t>(crcPtr[0]) << 24) |
        (static_cast<uint32_t>(crcPtr[1]) << 16) |
        (static_cast<uint32_t>(crcPtr[2]) << 8) |
        (static_cast<uint32_t>(crcPtr[3]));

    // retourne uniquement les données originales (sans CRC) pour la suite du pipeline.
    DynamicDataBuffer originalData(dataLength, data.data());

    //"true" si CRC recalculé == CRC transmis, sinon données corrompues.
    return std::pair<bool, DynamicDataBuffer>(computedCrc32 == dataCrc32, originalData);
}


//===================================================================
// Network Driver Physical layer implementation
//===================================================================
LinkLayerLow::LinkLayerLow(NetworkDriver* driver, const Configuration& config)
    : m_driver(driver)
    , m_sendingBuffer(config.get(Configuration::LINK_LAYER_LOW_SENDING_BUFFER_SIZE))
    , m_receivingBuffer(config.get(Configuration::LINK_LAYER_LOW_RECEIVING_BUFFER_SIZE))
    , m_stopReceiving(true)
    , m_stopSending(true)
{
    m_encoderDecoder = DataEncoderDecoder::CreateEncoderDecoder(config);
}

LinkLayerLow::~LinkLayerLow()
{
    stop();
    m_driver = nullptr;
}

void LinkLayerLow::start()
{
    stop();

    start_receiving();
    start_sending();
}

void LinkLayerLow::stop()
{
    stop_receiving();
    stop_sending();
}

bool LinkLayerLow::dataReceived() const
{
    return m_receivingBuffer.canRead<DynamicDataBuffer>();
}

DynamicDataBuffer LinkLayerLow::encode(const DynamicDataBuffer& data) const
{
    return m_encoderDecoder->encode(data);
}

std::pair<bool, DynamicDataBuffer> LinkLayerLow::decode(const DynamicDataBuffer& data) const
{
    return m_encoderDecoder->decode(data);
}

void LinkLayerLow::start_receiving()
{
    m_stopReceiving = false;
    m_receivingThread = std::thread(&LinkLayerLow::receiving, this);
}

void LinkLayerLow::stop_receiving()
{
    m_stopReceiving = true;
    if (m_receivingThread.joinable())
    {
        m_receivingThread.join();
    }
}

void LinkLayerLow::start_sending()
{
    m_stopSending = false;
    m_sendingThread = std::thread(&LinkLayerLow::sending, this);
}

void LinkLayerLow::stop_sending()
{
    m_stopSending = true;
    if (m_sendingThread.joinable())
    {
        m_sendingThread.join();
    }
}


void LinkLayerLow::receiving()
{
    while (!m_stopReceiving)
    {
        if (dataReceived())
        {
            DynamicDataBuffer data = m_receivingBuffer.pop<DynamicDataBuffer>();
            std::pair<bool, DynamicDataBuffer> dataBuffer = decode(data);
            if (dataBuffer.first) // Les donnees recues sont correctes et peuvent etre utilisees
            {
                Frame frame = Buffering::unpack<Frame>(dataBuffer.second);
                m_driver->getLinkLayer().receiveData(frame);
            }
            else
            {
                // Les donnees recues sont corrompues et doivent etre delaissees
                Logger log(std::cout);
                log << m_driver->getMACAddress() << " : Corrupted data received" << std::endl;
            }
        }
    }
}

void LinkLayerLow::sending()
{
    while (!m_stopSending)
    {
        if (m_driver->getLinkLayer().dataReady())
        {
            Frame dataFrame = m_driver->getLinkLayer().getNextData();
            DynamicDataBuffer buffer = encode(Buffering::pack<Frame>(dataFrame));
            sendData(buffer);
        }
    }
}

void LinkLayerLow::receiveData(const DynamicDataBuffer& data)
{
    // Si le buffer est plein, on fait juste oublier les octets recus du cable
    // Sinon, on ajoute les octets au buffer
    if (m_receivingBuffer.canWrite<DynamicDataBuffer>(data))
    {
        m_receivingBuffer.push(data);
    }
    else
    {
        Logger log(std::cout);
        log << m_driver->getMACAddress() << " : Physical reception buffer full... data discarded" << std::endl;
    }
}

void LinkLayerLow::sendData(DynamicDataBuffer data)
{
    // Envoit une suite d'octet sur le cable connecte
    m_driver->sendToCard(data);
}