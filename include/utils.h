#ifndef UTILS_H
#define UTILS_H

#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <netinet/in.h>


//microsecond timer(us)
uint64_t now_us(void);


 //2. UDP SOCKET ("MAILBOX") HELPERS-------------------
 //create udp socket on local adress and port,pass 0 to let the OS pick any free port
 //returns 1 or 0>
int udp_open_and_bind(uint16_t local_port);


 //fills out_address with an ipv4 address and port,
 //used to pass it directly to sendto()
bool udp_make_address(const char *ip_string,
                      uint16_t port,
                      struct sockaddr_in *out_address);


 // 3. MICROSECOND EVENT LOGGER-----------------

typedef struct {
    FILE *file_handle;          /* Open C file pointer for writing log lines */
    const char *component_name; /* "SENDER", "EMULATOR", or "RECEIVER"       */
} Logger;

/* opens file path for logging. */
bool log_open(Logger *logger, const char *file_path, const char *component_name);

/*
log data, example output:
 *   1482910455,SENDER,DATA_SEND,seq=0,len=1024,rto_us=100000
 */
void log_event(Logger *logger, const char *event_name, const char *format, ...);

/* Closes the log file cleanly if open. */
void log_close(Logger *logger);

#endif /* UTILS_H */
