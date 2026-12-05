#include <stdio.h>
#include <string.h>
#include <arpa/inet.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>
#include <errno.h>

#define __USE_POSIX199309
#include <time.h>

#include "common.h"

long get_monotonic_ms() {
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time) == -1) {
        abort();
    }
    long ms = (long)time.tv_sec * 1000 + time.tv_nsec / 1000000;
    return ms;
}

int max(int x, int y) {
    return x > y ? x : y;
}

Connection make_connection(struct sockaddr_in *peer_addr_in, int wlength) {
    Connection conn;
    if (peer_addr_in == NULL) {
        conn.peer_addr_in.sin_port = 0;
    } else {
        conn.peer_addr_in = *peer_addr_in;
    }
    conn.next_seq = 0;
    conn.last_ack_rcvd = 0;
    conn.last_ack_sent = 0;
    conn.packets_processed = 0;
    conn.rtt_variance = -1;
    conn.rtt_smoothed = -1;
    conn.wlength = wlength;

    conn.recv_buff = (ReceivedPacket *)calloc(wlength + 1, sizeof(ReceivedPacket));
    conn.sent_buff = (SentPacket *)calloc(wlength + 1, sizeof(SentPacket));

    return conn;
}

Header make_ack_header(uint ack) {
    Header header;
    header.checksum = 0;
    header.flags = MASK_ACK;
    header.sync = ack;
    header.length = 0;
    return header;
}

Header make_seq_header(uint seq, ushort payload_len) {
    Header header;
    header.checksum = 0;
    header.flags = MASK_SEQ;
    header.sync = seq;
    header.length = payload_len;
    return header;
}

ushort calc_checksum(void *packet, int length)
{
    ulong checksum = 0;

    // my protocol specifies 16 bit checksum
    const int word_size = 2;
    ushort *words = (ushort *)packet;

    // add each word together
    while (length >= word_size) {
        checksum += *words;
        words++;
        length -= word_size;
    }

    // add leftover byte if any
    if (length > 0) {
        checksum += (*(byte *)words) & 0xFF00;
    }

    // fold to fit word size
    checksum = (checksum >> 16) + (checksum & 0xFFFF);
    checksum = ~checksum;
    
    return (ushort)checksum;
}

byte checksum_is_valid(void *packet, int length) {
    ushort *checksum_ptr = (ushort *)packet;
    
    ushort claim = ntohs(*checksum_ptr);
    *checksum_ptr = 0;
    ushort actual = calc_checksum(packet, length);
    *checksum_ptr = htons(claim);

    return claim == actual;
}

size_t packet_length(Header *header) {
    size_t len = 0;
    len += HEADER_NETWORK_SIZE;
    len += header->length;
    return len;
}

uint increment_sync(uint sync_num, uint max_num) {
    return (sync_num + 1) % (max_num + 1);
}

uint decrement_sync(uint sync_num, uint max_num) {
    if (sync_num == 0) {
        return max_num;
    } else {
        return sync_num - 1;
    }
}

byte is_invalid_ack(uint received_ack, uint last_ack, uint curr_seq) {
    return (
        ((last_ack < curr_seq) && (received_ack < last_ack || received_ack > curr_seq)) ||
        ((last_ack > curr_seq) && (received_ack < last_ack && received_ack > curr_seq)) ||
        (last_ack == curr_seq)
    );
}

byte is_window_full(Connection *conn) {
    return (increment_sync(conn->next_seq, conn->wlength) == conn->last_ack_rcvd);
}

void add_to_recv_buff(Connection *conn, byte *payload, ushort len, uint seq) {
    ReceivedPacket *slot = &conn->recv_buff[seq];
    if (slot->payload != NULL) {
        free(slot->payload);
        slot->payload = NULL;
    }
    slot->payload_len = len;
    slot->payload = payload;
}

void add_to_send_buff(Connection *conn, byte *payload, ushort len, uint seq) {
    SentPacket *slot = &(conn->sent_buff[seq]);
    if (slot->payload != NULL && slot->payload != payload) {
        free(slot->payload);
        slot->payload = NULL;
    }
    slot->payload_len = len;
    slot->payload = payload;
    slot->retries = 0;
    slot->time = monotonic_ms;
}

int send_packet(int sender_fd, Connection *conn, Header *header, byte *payload) 
{
    // normalize edge cases
    if (payload == NULL) {
        header->length = 0;
    } else if (header->length > MSS) { // possibly should do a more restrictive check than this?
        header->length = MSS;
    }

    if (header->flags & MASK_SEQ && header->sync && conn->next_seq && is_window_full(conn)) {
        return ERR_WINDOW_FULL;
    }
    
    // prepare for network
    size_t packet_len = packet_length(header); 
    void *packet = malloc(packet_len);
    if (packet == NULL) {
        return ERR_OUT_OF_MEM;
    }

    // map the network packet fields (according to protocol)
    ushort *ptr_checksum = ((ushort *)(packet));
    byte *ptr_flags = ((byte *)((byte *)ptr_checksum + sizeof(*ptr_checksum)));
    uint *ptr_sync = ((uint *)((byte *)ptr_flags + sizeof(*ptr_flags)));
    ushort *ptr_length = ((ushort *)((byte *)ptr_sync + sizeof(*ptr_sync)));
    byte *ptr_payload = ((byte *)((byte *)ptr_length + sizeof(*ptr_length))); 

    // pack and build the packet
    *ptr_checksum = 0;
    *ptr_flags = header->flags; // no need to do endian conversion on 1-byte data
    *ptr_sync = htonl(header->sync);
    *ptr_length = htons(header->length);
    if (payload != NULL) {
        memcpy(ptr_payload, payload, header->length); // no need to do endian conversion on a byte array
    }
    *ptr_checksum = htons(calc_checksum(packet, packet_len)); // seal it with the checksum

    // actually send it
    const struct sockaddr *addr = (const struct sockaddr *)(&conn->peer_addr_in);
    socklen_t addr_len = sizeof(conn->peer_addr_in);
    int bytes_sent;
    do {
        bytes_sent = sendto(sender_fd, packet, packet_len, 0, addr, addr_len);
    } while (bytes_sent < 0 && (errno == EAGAIN || errno == EINTR));
    if (bytes_sent < 0) {
        return ERR;
    }

    // throw away packet pointer, keep payload pointer
    free(packet); 
    packet = NULL;

    // add to sent buffer if needed
    if (header->flags & MASK_SEQ) {
        add_to_send_buff(conn, payload, header->length, header->sync);
        conn->next_seq = increment_sync(header->sync, conn->wlength);
    }

    // [DEBUG] //
    printf("Sending: ");
    if (header->flags & MASK_SEQ) printf("[SEQ ");
    if (header->flags & MASK_ACK) printf("[ACK ");
    printf("%d]\n", header->sync);
    // [DEBUG] //

    return bytes_sent;
}

int receive_packet(int receiver_fd, Connection *conn) {
    void *packet = malloc(MSS);
    if (packet == NULL) {
        return ERR_OUT_OF_MEM;
    }

    // ask OS for pending packets
    struct sockaddr *addr = (struct sockaddr *)(&conn->peer_addr_in);
    socklen_t addr_len = sizeof(conn->peer_addr_in);
    ssize_t packet_len;
    do {
        packet_len = recvfrom(receiver_fd, packet, MSS, 0, addr, &addr_len);
    } while (packet_len < 0 && (errno == EINTR));
    if (packet_len < 0) {
        free(packet);
        return ERR;
    } else if ((size_t)packet_len < HEADER_NETWORK_SIZE) {
        free(packet);
        return ERR_LENGTH_MISMATCH;
    }

    // abort if corrupted
    byte corrupted = !checksum_is_valid(packet, packet_len);
    if (corrupted) {
        free(packet);
        return ERR_CORRUPTED;
    }

    // map the network packet fields (according to protocol)
    ushort *ptr_checksum = ((ushort *)(packet));
    byte *ptr_flags = ((byte *)((byte *)ptr_checksum + sizeof(*ptr_checksum)));
    uint *ptr_sync = ((uint *)((byte *)ptr_flags + sizeof(*ptr_flags)));
    ushort *ptr_length = ((ushort *)((byte *)ptr_sync + sizeof(*ptr_sync)));
    byte *ptr_payload = ((byte *)((byte *)ptr_length + sizeof(*ptr_length))); 

    // extract the header data, doing byte reordering where needed
    Header header;
    header.checksum = ntohs(*ptr_checksum);
    header.flags = *ptr_flags; // no need to do endian conversion on 1-byte data
    header.sync = ntohl(*ptr_sync);
    header.length = ntohs(*ptr_length);

    // verify length, aborting on mismatch
    size_t actual_payload_len = packet_len - ((byte *)ptr_payload - (byte *)ptr_checksum);
    if (actual_payload_len != header.length) {   
        free(packet);
        return ERR_LENGTH_MISMATCH;
    }

    // realloc to save memory
    byte *payload = NULL; 
    if (header.length > 0) {
        payload = malloc(header.length);
        if (payload == NULL) {
            free(packet);
            return ERR_OUT_OF_MEM;
        }
        memcpy(payload, ptr_payload, header.length);
    }
    
    free(packet);

    // [DEBUG] //
    printf("Received: ");
    if (header.flags & MASK_SEQ) printf("[SEQ ");
    if (header.flags & MASK_ACK) printf("[ACK ");
    printf("%d]\n", header.sync);
    // [DEBUG] //

    if (header.flags & MASK_SEQ) {
        uint next_ack = conn->last_ack_sent;

        // decide whether to add to buffer
        if (header.sync == conn->last_ack_sent) {
            add_to_recv_buff(conn, payload, header.length, header.sync);
            next_ack = increment_sync(next_ack, conn->wlength);
        }

        // acknowledge
        Header ack_header = make_ack_header(next_ack);
        int res = send_packet(receiver_fd, conn, &ack_header, NULL);
        if (res < 0) {
            perror("send_packet(ack_header)");
        }
        conn->last_ack_sent = ack_header.sync;
    } else if (header.flags & MASK_ACK) {
        // ignore invalid ACKs
        if (is_invalid_ack(header.sync, conn->last_ack_rcvd, conn->next_seq)) {
            return ERR_INVALID_ACK;
        }

        // take normal ACKs as an opportunity to update roundtrip variables
        if (header.sync == conn->next_seq 
                && conn->sent_buff[decrement_sync(header.sync, conn->wlength)].retries == 0
        ) {
            int roundtrip = 
                (int)(monotonic_ms - conn->sent_buff[decrement_sync(header.sync, conn->wlength)].time);

            if (conn->rtt_variance < 0) {
                conn->rtt_variance = (int)((1/2.0)*roundtrip);
            } else {
                conn->rtt_variance = (int)((3/4.0)*conn->rtt_variance + (1/4.0)*abs(roundtrip - conn->rtt_smoothed));
            }

            if (conn->rtt_smoothed < 0) {
                conn->rtt_smoothed = roundtrip;
            } else {
                conn->rtt_smoothed = (int)((7/8.0)*conn->rtt_smoothed + (1/8.0)*roundtrip);
            }       
        }

        // accept valid ACKs
        conn->last_ack_rcvd = header.sync;

        // resend packets when requested
        uint stop_seq = conn->next_seq;
        for (uint seq = header.sync; seq != stop_seq; seq = increment_sync(seq, conn->wlength)) {
            SentPacket *pending_pkt = &(conn->sent_buff[seq]);

            int retries = pending_pkt->retries;
            if (retries >= MAX_RETRIES) {
                perror("max retries exceeded");
                return ERR_MAX_RETRIES;
            }

            Header header = make_seq_header(seq, pending_pkt->payload_len);
            int res = send_packet(receiver_fd, conn, &header, pending_pkt->payload);
            if (res < 0) {
                printf("Error resending packet %d (error %d)\n", header.sync, res);
            }

            pending_pkt->retries = retries + 1;
        }
        conn->next_seq = stop_seq;
    }

    return packet_len;
}