#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "common.h"

#define ARG_COUNT 4
#define NUM_FDS 2

typedef struct Args {
    struct in_addr network_ip;
    unsigned short network_port;
    int wlength;
} Args;

/// @brief Prints the usage/help message
/// @param program argv[0]
static void usage(const char *program)
{
    fprintf(stderr, "Usage: %s <network-ip> <network-port> <window-length>\n", program);
}

/// @brief Handles parsing of command line arguments
/// @param argc number of arguments entered
/// @param argv the arguments themselves
/// @param args_out where to output the parsed arguments
/// @return OK/ERR
static int parse_args(int argc, char **argv, Args *args_out) 
{
    if (argc != ARG_COUNT) {
        return ERR;
    }

    int res = inet_pton(AF_INET, argv[1], &args_out->network_ip);
    if (res == 0) {
        fprintf(stderr, "Invalid IPv4 address: %s\n", argv[1]);
        return ERR;
    } else if (res < 0) {
        perror("inet_pton");
        return ERR;
    }

    args_out->network_port = (unsigned short)strtoul(argv[2], NULL, 10);
    
    int wlength = (int)(strtol(argv[3], NULL, 10));
    printf("%d\n", wlength);
    if (wlength < 0 || wlength > 1000) {
        fprintf(stderr, "Invalid Window Length: %d\n", wlength);
        return ERR;
    }
    args_out->wlength = wlength;

    return OK;
}

// ------------------------------------------------------------------------- //

/// @brief Initializes the client's socket file descriptor and the peer's socket address
/// @param args the command line arguments
/// @param sockaddr where to write the peer's socket addr
/// @param client_fd where to write the client's socket fd
/// @return OK/ERR
static int sock_init(Args args, struct sockaddr_in *sockaddr, int *client_fd) 
{
    *client_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (*client_fd < 0) {
        perror("socket");
        return ERR;
    }

    sockaddr->sin_family = AF_INET; // IPv4
    sockaddr->sin_port = htons(args.network_port);
    sockaddr->sin_addr = args.network_ip;

    return OK;
}

static int on_user_input(int client_fd, Connection *conn, char buffer[MSS - HEADER_NETWORK_SIZE]) 
{
    int res = OK;

    if (is_window_full(conn)) {
        printf("Unable to process input. Window full.\n");
        return ERR_WINDOW_FULL;
    }

    int max_length = MSS - HEADER_NETWORK_SIZE;
    if (fgets(buffer, max_length, stdin) == NULL) {
        return ERR_STDIN_CLOSED;
    }
    if (strlen(buffer) > 0) {
        buffer[strlen(buffer) - 1] = '\0'; // remove '\n'
    }

    ushort payload_len = (ushort)(strlen(buffer) + 1);
    byte *payload = (byte *)malloc(payload_len);
    if (payload == NULL) {
        return ERR_OUT_OF_MEM;
    }
    memcpy(payload, buffer, payload_len);
    
    Header header = make_seq_header(conn->next_seq, payload_len);
    res = send_packet(client_fd, conn, &header, payload);
    if (res < 0) {
        perror("send_packet");
    }

    return res;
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

        FILE *file;
        do {
            file = fopen("./ProcessedMessages.txt", "a");
        } while (file == NULL && errno == EINTR); 
        if (file == NULL) {
            perror("fopen");
            return ERR;
        }

        int bytes = 0;
        do {
            bytes += fwrite(payload, sizeof(byte), max(0, payload_len - 1 - bytes), file);
        } while (bytes < 0 && errno == EINTR);
        if (bytes < 0) {
            perror("fwrite");
            return ERR;
        }

        char newline = '\n';
        bytes = fwrite(&newline, sizeof(char), 1, file);
        if (bytes < 0) {
            perror("fwrite");
            return ERR;
        }

        int res = fclose(file);
        if (res < 0) {
            perror("fclose");
            return ERR;
        }

        conn->packets_processed++;
    }

    return res;
}

/// @brief Main client loop
static int main_loop(struct pollfd *fds_watched, int client_fd, Connection *conn) 
{
    int res = OK;

    char input_buff[MSS - HEADER_NETWORK_SIZE];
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
        for (int i = 0; i < NUM_FDS; i++) {
            fds_watched[i].revents = 0;
        }
        
        // wait for poll event
        int ready = poll(fds_watched, NUM_FDS, next_wait);
        if (ready < 0 && errno == EINTR) {
            continue;
        } else if (ready < 0) {
            perror("poll");
            return ERR;
        }

        if (fds_watched[0].revents & (POLLIN | POLLHUP)) {
            res = on_user_input(client_fd, conn, input_buff);
            if (res == ERR_STDIN_CLOSED) {
                break;
            }
        }

        if (fds_watched[1].revents & POLLIN) {
            res = on_packet_arrived(client_fd, conn);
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

            Header header = make_seq_header(seq, pending_pkt->payload_len);
            res = send_packet(client_fd, conn, &header, pending_pkt->payload);
            if (res < 0) {
                printf("Error resending packet %d\n", header.sync);
            }

            pending_pkt->retries = retries + 1;
        }
        conn->next_seq = stop_seq;
    }

    return OK;
}

/// @brief Entry point
int main(int argc, char **argv)
{
    int res = OK;

    // parse args
    Args args = {0};
    res = parse_args(argc, argv, &args);
    if (res < 0) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }

    // init socket stuff
    struct sockaddr_in peer = {0};
    int client_fd = -1;
    res = sock_init(args, &peer, &client_fd);
    if (res < 0) {
        return EXIT_FAILURE;
    }

    // init poll structure
    struct pollfd fds_watched[NUM_FDS] = {
        { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 },
        { .fd = client_fd, .events = POLLIN, .revents = 0 },
    };

    // get ready for input 
    setvbuf(stdin, NULL, _IONBF, 0);
    printf("Type lines quickly, or paste several lines. Echoes print as they arrive.\n");
    printf("Ctrl+D exits.\n");

    // main loop
    Connection conn = make_connection(&peer, args.wlength);
    res = main_loop(fds_watched, client_fd, &conn);
    if (res != OK) {
        res = EXIT_FAILURE;
    }

    close(client_fd);
    return res;
}
