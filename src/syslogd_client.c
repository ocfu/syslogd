#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include "version.h"

#define DEFAULT_PORT 514

const char *facility_names[] = {
    "kern", "user", "mail", "daemon", "auth", "syslog", "lpr", "news",
    "uucp", "cron", "authpriv", "ftp", "ntp", "audit", "alert", "at",
    "local0", "local1", "local2", "local3",
    "local4", "local5", "local6", "local7"
};

const char *severity_names[] = {
    "emergency", "alert", "critical", "error",
    "warning", "notice", "info", "debug"
};

int get_facility(const char *name) {
    for (int i = 0; i < (int)(sizeof(facility_names)/sizeof(facility_names[0])); ++i) {
        if (strcmp(name, facility_names[i]) == 0)
            return i;
    }
    return -1;
}

int get_severity(const char *name) {
    for (int i = 0; i < (int)(sizeof(severity_names)/sizeof(severity_names[0])); ++i) {
        if (strcmp(name, severity_names[i]) == 0)
            return i;
    }
    return -1;
}

int main(int argc, char *argv[]) {
    const char *server_ip = NULL;
    const char *message = NULL;
    int port = DEFAULT_PORT;
    int facility = 1; // user
    int severity = 6; // info
    int use_tcp = 0;

    int opt;
    while ((opt = getopt(argc, argv, "p:f:s:tV")) != -1) {
        switch (opt) {
            case 'V':
                printf("syslogd_client %s\n", SYSLOGD_VERSION);
                return 0;
            case 'p':
                port = atoi(optarg);
                break;
            case 'f': {
                int f = get_facility(optarg);
                if (f < 0) {
                    printf("Unknown facility: %s\n", optarg);
                    return 1;
                }
                facility = f;
                break;
            }
            case 's': {
                int s = get_severity(optarg);
                if (s < 0) {
                    printf("Unknown severity: %s\n", optarg);
                    return 1;
                }
                severity = s;
                break;
            }
            case 't':
                use_tcp = 1;
                break;
            default:
                printf("Usage: %s [-p port] [-f facility] [-s severity] [-t] <server_ip> <message>\n", argv[0]);
                return 1;
        }
    }

    if (optind + 2 > argc) {
        printf("Usage: %s [-p port] [-f facility] [-s severity] [-t] <server_ip> <message>\n", argv[0]);
        return 1;
    }

    server_ip = argv[optind];
    message = argv[optind + 1];

    int sockfd = socket(AF_INET, use_tcp ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (sockfd < 0) {
        perror("socket");
        return 1;
    }

    struct sockaddr_in server_addr;
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(port);
    if (inet_pton(AF_INET, server_ip, &server_addr.sin_addr) <= 0) {
        perror("inet_pton");
        close(sockfd);
        return 1;
    }

    int pri = facility * 8 + severity;
    char syslog_msg[256];
    snprintf(syslog_msg, sizeof(syslog_msg), "<%d>%s", pri, message);

    if (use_tcp) {
        size_t length = strlen(syslog_msg);
        if (length > sizeof(syslog_msg) - 2) {
            length = sizeof(syslog_msg) - 2;
        }
        syslog_msg[length++] = '\n';
        syslog_msg[length] = '\0';

        signal(SIGPIPE, SIG_IGN);
        if (connect(sockfd, (struct sockaddr *)&server_addr,
                    sizeof(server_addr)) < 0) {
            perror("connect");
            close(sockfd);
            return 1;
        }

        size_t sent = 0;
        while (sent < length) {
            ssize_t result = send(sockfd, syslog_msg + sent, length - sent, 0);
            if (result <= 0) {
                perror("send");
                close(sockfd);
                return 1;
            }
            sent += (size_t)result;
        }
    } else {
        ssize_t sent = sendto(sockfd, syslog_msg, strlen(syslog_msg), 0,
                              (struct sockaddr *)&server_addr,
                              sizeof(server_addr));
        if (sent < 0) {
            perror("sendto");
            close(sockfd);
            return 1;
        }
    }

    printf("Sent syslog message over %s to %s:%d (facility=%s, severity=%s)\n",
           use_tcp ? "TCP" : "UDP", server_ip, port,
           facility_names[facility], severity_names[severity]);
    close(sockfd);
    return 0;
}
