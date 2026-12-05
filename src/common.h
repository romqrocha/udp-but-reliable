#ifndef COMMON_H
#define COMMON_H

#define TRUE 1
#define FALSE 0

#define OK 0
#define ERR -1
#define ERR_CORRUPTED -2
#define ERR_OUTSIDE_WINDOW -3
#define ERR_OUT_OF_ORDER -4
#define ERR_STDIN_CLOSED -5
#define ERR_MAX_RETRIES -6
#define ERR_OUT_OF_MEM -7
#define ERR_LENGTH_MISMATCH -8
#define ERR_INVALID_ACK -9
#define ERR_WINDOW_FULL -10

#define WINDOW_LENGTH 2
#define MAX_USER_INPUT 64
#define MSS 1024
#define BUFFER_SIZE (WINDOW_LENGTH + 1) * MSS
#define MAX_RTT_MS 500
#define MAX_RETRIES 4
#define MIN_RTTVAR_MS 20
#define DEFAULT_PACKET_TIMEOUT_MS 3000

typedef unsigned long ulong;
typedef unsigned int uint;
typedef unsigned short ushort;
typedef unsigned char byte;

#define MASK_SEQ 1
#define MASK_ACK 2
#define HEADER_NETWORK_SIZE (2*sizeof(ushort) + sizeof(byte) + sizeof(uint))
typedef struct Header2 {
    ushort checksum;
    byte flags;
    uint sync;
    ushort length;
} Header2;
Header2 make_ack_header(uint ack);
Header2 make_seq_header(uint seq, ushort payload_len);

typedef struct SentPacket {
    long time;
    uint retries;
    ushort payload_len;
    byte *payload;
} SentPacket;

typedef struct ReceivedPacket {
    ushort payload_len;
    byte *payload;
} ReceivedPacket;

typedef struct Connection {
    struct sockaddr_in peer_addr_in;
    uint next_seq;
    uint last_ack_rcvd;
    uint last_ack_sent;
    uint packets_processed;
    int rtt_variance;
    int rtt_smoothed;
    SentPacket sent_buff[WINDOW_LENGTH + 1];
    ReceivedPacket recv_buff[WINDOW_LENGTH + 1];
} Connection;
Connection make_connection(struct sockaddr_in *peer_addr_in);
void add_to_recv_buff(Connection *conn, byte *payload, ushort len, uint seq);
void add_to_send_buff(Connection *conn, byte *payload, ushort len, uint seq);

/// @return The monotonic time in milliseconds 
long get_monotonic_ms();
#define monotonic_ms get_monotonic_ms()

/// @brief Calculates the checksum of the whole packet
/// @attention For consistency, this should only be called on a packet using network byte order
/// @param packet a pointer to the start of the packet packet
/// @param length the total length of the packet
/// @return the checksum as a 16-bit value
ushort calc_checksum(void *packet, int length);

/// @brief Validates the checksum of some packet
/// @attention For consistency, this should only be called on a packet using network byte order
/// @param packet packet being validated
/// @return 1 if checksum is valid, 0 otherwise
byte checksum_is_valid(void *packet, int length);

/// @brief Returns the length of the entire network packet in bytes
/// @param header the packet's header
size_t packet_length(Header2 *header);

/// @brief Increments a SEQ Number, ACK Number, or similar by wrapping around the window length
/// @param sync_num the number to be incremented
/// @return the incremented number
uint increment_sync(uint sync_num);

/// @brief Decrements a SEQ Number, ACK Number, or similar by wrapping around the window length
/// @param sync_num the number to be decremented
/// @return the decremented number
uint decrement_sync(uint sync_num);

/// @brief Checks if the received ACK number is invalid, given the last received ACK and the current SEQ number. 
/// @param received_ack the ACK number to validate 
/// @param last_ack the last received ACK number
/// @param curr_seq the current SEQ number
/// @return 1 if invalid, otherwise 0
byte is_invalid_ack(uint received_ack, uint last_ack, uint curr_seq);

/// @brief Checks if the connection's send window is full
/// @param conn connection info
/// @return 1 if window is full, otherwise 0
byte is_window_full(Connection *conn);

/// @brief Send a payload
/// @param sender_fd the socket fd used for sending the message
/// @param conn connection info
/// @param header packet metadata
/// @param payload the payload being sent
/// @return Number of bytes sent (>= 0) / ERR / ERR_OUT_OF_MEM
int send_packet(int sender_fd, Connection *conn, Header2 *header, byte *payload);

/// @brief Receive a packet
/// @param receiver_fd the socket fd used for receiving the message
/// @param conn connection info
/// @return Number of bytes received (>= 0) / ERR / ERR_LENGTH_MISMATCH / ERR_CORRUPTED / ERR_OUT_OF_MEM / ERR_INVALID_ACK
int receive_packet(int receiver_fd, Connection *conn);
 
/// @return Returns x if it's bigger, otherwise returns y 
int max(int x, int y);

#endif
