#include "utils.h"

#include <stdarg.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>

uint64_t now_us(void) {
    struct timespec time_spec;
    clock_gettime(CLOCK_MONOTONIC, &time_spec);

    /* Convert seconds to microseconds (* 1,000,000) and nanoseconds to microseconds (/ 1,000) */
    uint64_t seconds_in_us     = (uint64_t)time_spec.tv_sec * 1000000ULL;
    uint64_t nanoseconds_in_us = (uint64_t)time_spec.tv_nsec / 1000ULL; //ULL:unsigned longlong 64bit integer
    return seconds_in_us + nanoseconds_in_us;
}

int udp_open_and_bind(uint16_t local_port) {
    /* Step 1: Ask Linux for an IPv4 (AF_INET) UDP datagram (SOCK_DGRAM) socket */
    int socket_fd = socket(AF_INET, SOCK_DGRAM, 0);//0:pick default udp datagrams
    if (socket_fd < 0) {
        perror("socket() failed");
        return -1;
    }

    /* Allow immediate reuse of the port if we restart the program quickly */
    int reuse_flag = 1;
    setsockopt(socket_fd, SOL_SOCKET, SO_REUSEADDR, &reuse_flag, sizeof(reuse_flag));

    /* Step 2: Build the mailbox address card for 127.0.0.1:local_port */
    struct sockaddr_in local_address;
    if (!udp_make_address("127.0.0.1", local_port, &local_address)) {
        close(socket_fd);
        return -1;
    }

    /* Step 3: Attach (bind) our socket to that port number */
    if (bind(socket_fd, (struct sockaddr *)&local_address, sizeof(local_address)) < 0) {
        perror("bind() failed");
        close(socket_fd);
        return -1;
    }

    return socket_fd;
}

bool udp_make_address(const char *ip_string,
                      uint16_t port,
                      struct sockaddr_in *out_address) {
    if (ip_string == NULL || out_address == NULL) {
        return false;
    }

    /* Zero out the entire struct first so no leftover stack garbage remains */
    memset(out_address, 0, sizeof(*out_address)); //linux expects the sockaddr_in addr to be zeroed.

    out_address->sin_family = AF_INET;          /* IPv4 address family              */
    out_address->sin_port   = htons(port);      /* Port in network byte order       */

    /* Convert text IP like "127.0.0.1" into binary network bytes */
    int ok = inet_pton(AF_INET, ip_string, &out_address->sin_addr);
    return (ok == 1);
}

bool log_open(Logger *logger, const char *file_path, const char *component_name) {
    if (logger == NULL || file_path == NULL) {
        return false;
    }

    logger->file_handle = fopen(file_path, "w");
    if (logger->file_handle == NULL) {
        perror("fopen(log_file) failed");
        return false;
    }

    logger->component_name = (component_name != NULL) ? component_name : "UNKNOWN";
    return true;
}

void log_event(Logger *logger, const char *event_name, const char *format, ...) {
    if (logger == NULL || logger->file_handle == NULL) {
        return;
    }

    uint64_t timestamp_us = now_us();
    fprintf(logger->file_handle, "%llu,%s,%s,",
            (unsigned long long)timestamp_us,
            logger->component_name,
            event_name);

    /* Write the caller's custom printf-style details */
    va_list args;
    va_start(args, format);
    vfprintf(logger->file_handle, format, args);
    va_end(args);

    fprintf(logger->file_handle, "\n");
    fflush(logger->file_handle);
}

void log_close(Logger *logger) {
    if (logger != NULL && logger->file_handle != NULL) {
        fclose(logger->file_handle);
        logger->file_handle = NULL;
    }
}
