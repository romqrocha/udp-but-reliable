#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>
#include <string.h>
#include <poll.h>
#include <errno.h>

#include "common.h"

#define ARG_COUNT 3

typedef struct Args {
    unsigned short port;
    int wlength;
} Args;

/// @brief Handles the parsing of command line arguments
/// @param argc number of arguments entered
/// @param argv the arguments themselves
/// @param args_out where to output the parsed arguments
/// @return OK/ERR
static int parse_args(int argc, char **argv, Args *args_out) 
{
    if (argc != ARG_COUNT) {
        return ERR;
    }

    args_out->port = (unsigned short)strtoul(argv[1], NULL, 10);

    int wlength = (int)(strtol(argv[2], NULL, 10));
    printf("%d\n", wlength);
    if (wlength < 0 || wlength > 1000) {
        fprintf(stderr, "Invalid Window Length: %d\n", wlength);
        return ERR;
    }
    args_out->wlength = wlength;

    return OK;
}

/// @brief Prints the usage/help message
/// @param program argv[0]
static void usage(const char *program)
{
    fprintf(stderr, "Usage: %s <listen-port> <window-length>\n", program);
}

/// @brief Initializes the socket's file descriptor and local listening address, and also binds it.
/// @param port the port to listen on
/// @param server_fd where to write the socket fd 
/// @param sockaddr where to write the socket addr
/// @return OK/ERR
static int sock_init_local(unsigned short port, int *server_fd, struct sockaddr_in *sockaddr) 
{
    *server_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (*server_fd < 0) {
        perror("socket");
        return ERR;
    }

    sockaddr->sin_family = AF_INET; // IPv4
    sockaddr->sin_port = htons(port);
    sockaddr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    int res = bind(*server_fd, (struct sockaddr *)sockaddr, sizeof(*sockaddr));
    if (res < 0) {
        perror("bind");
        return ERR;
    }

    return OK;
}

static int on_packet_arrived(int receiver_fd, Connection *conn) 
{
    int res = OK;

    ssize_t bytes_received = receive_packet(receiver_fd, conn);
    if (bytes_received < 0) {
        return bytes_received;
    }

    uint next_to_process = conn->packets_processed % (conn->wlength + 1);
    if (next_to_process == decrement_sync(conn->last_ack_sent, conn->wlength)) {
        byte *payload = conn->recv_buff[next_to_process].payload;
        ushort payload_len = conn->recv_buff[next_to_process].payload_len;
        ushort reply_payload_len = payload_len + 1;
        
        // leave space for ">"
        byte *reply_payload = malloc(reply_payload_len);
        if (reply_payload == NULL) {
            return ERR_OUT_OF_MEM;
        }
        
        // Just add ">" to the reply
        reply_payload[0] = '>';
        memcpy(reply_payload + 1, payload, payload_len);

        Header reply_header = make_seq_header(conn->next_seq, reply_payload_len);
        int res = send_packet(receiver_fd, conn, &reply_header, reply_payload);
        if (res < 0) {
            perror("send_packet(reply_header)");
        }

        conn->packets_processed++;
    }

    return res;
}

/// @brief Main server loop 
static int main_loop(struct pollfd *watched_fd, int server_fd, Connection *conn) 
{
    int res = OK;

    while (1) {
        // re-calculate packet timeout
        int timeout;
        if (conn->rtt_smoothed < 0 || conn->rtt_variance < 0) {
            timeout = DEFAULT_PACKET_TIMEOUT_MS;
        } else {
            timeout = conn->rtt_smoothed + max(MIN_RTTVAR_MS, 4*conn->rtt_variance);
        }
        for (uint i = 0; i < conn->sent_buff[conn->last_ack_rcvd].retries; i++) {
            timeout *= 2;
        }

        // re-calculate poll timeout
        int next_wait = -1;
        if (conn->last_ack_rcvd != conn->next_seq) {
            long timestamp = conn->sent_buff[conn->last_ack_rcvd].time;
            next_wait = max(0, timeout - (int)(monotonic_ms - timestamp));
        }

        // clear revents
        watched_fd->revents = 0;
        
        // wait for poll event
        int ready = poll(watched_fd, 1, next_wait);
        if (ready < 0 && errno == EINTR) {
            continue;
        } else if (ready < 0) {
            perror("poll");
            return ERR;
        }

        if (watched_fd->revents & POLLIN) {
            res = on_packet_arrived(server_fd, conn);
            if (res < 0 && res != ERR_CORRUPTED && res != ERR_LENGTH_MISMATCH) {
                // printf("Error on packet arrival (Error %d)\n", res);
            }
        }

        // resend any timed out packets
        uint stop_seq = conn->next_seq;
        for (uint seq = conn->last_ack_rcvd; seq != stop_seq; seq = increment_sync(seq, conn->wlength)) {
            SentPacket *pending_pkt = &(conn->sent_buff[seq]);
            
            if ((monotonic_ms - pending_pkt->time) < timeout) {
                continue;
            }

            printf("packet %d timed out at timeout=%dms\n", seq, timeout);

            int retries = pending_pkt->retries;
            if (retries >= MAX_RETRIES) {
                perror("max retries exceeded");
                return ERR_MAX_RETRIES;
            }

            Header header = make_seq_header(conn->last_ack_rcvd, pending_pkt->payload_len);
            res = send_packet(server_fd, conn, &header, pending_pkt->payload);
            if (res < 0) {
                printf("Error resending packet %d\n", header.sync);
            }

            pending_pkt->retries = retries + 1;
        }
        conn->next_seq = stop_seq;
    }
}

/// @brief Entry point
int main(int argc, char **argv)
{
    int res;

    // parse args
    Args args;
    res = parse_args(argc, argv, &args);
    if (res < 0) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }

    // init socket stuff
    int server_fd;
    struct sockaddr_in local = {0};
    res = sock_init_local(args.port, &server_fd, &local);
    if (res < 0) {
        close(server_fd);
        return EXIT_FAILURE;
    }

    struct pollfd watched_fd = { .fd = server_fd, .events = POLLIN, .revents = 0 };

    // get ready to listen
    printf("UDP server listening on 127.0.0.1:%u\n", args.port);
    fflush(stdout);

    Connection conn = make_connection(NULL, args.wlength);
    main_loop(&watched_fd, server_fd, &conn);

    return 0;
}
