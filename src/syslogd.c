// filepath: /syslogd/src/syslogd.c
/*
 * Configurable Syslog Server in C
 *
 * Options:
 *   -p <port>     UDP/TCP port to listen on (default 514)
 *   -l <logfile>  Path to log file (default /var/log/custom_syslog.log)
 *   -d            Run as daemon (default: run in foreground)
 *
 * Example:
 *   sudo ./syslogd_custom -p 5514 -l /tmp/test_syslog.log -d
 */

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include "syslogd_common.h"
#include "version.h"

#define BUFFER_SIZE 2048
#define TCP_BUFFER_SIZE (BUFFER_SIZE * 2)
#define MAX_TCP_CLIENTS 32
#define PID_FILE "/var/run/custom_syslog.pid"
#define STATUS_FILE "/var/run/custom_syslog.status"

const char *facility_names[] = {
    "kern", "user", "mail", "daemon", "auth", "syslog", "lpr", "news",
    "uucp", "cron", "authpriv", "ftp", "ntp", "audit", "alert", "at",
    "local0", "local1", "local2", "local3",
    "local4", "local5", "local6", "local7"};

const char *severity_names[] = {
    "emergency", "alert", "critical", "error",
    "warning", "notice", "info", "debug"};

volatile sig_atomic_t running = 1;
int syslog_port = DEFAULT_SYSLOGD_PORT;
char log_file[256] = DEFAULT_LOG_FILE;
long long max_log_size = DEFAULT_MAX_LOG_SIZE;
int max_log_files = DEFAULT_MAX_LOG_FILES;
int run_as_daemon = 0;

typedef struct {
   int nFd;
   struct sockaddr_in addr;
   char szBuffer[TCP_BUFFER_SIZE];
   size_t nLength;
} TcpClient;

void handle_signal(int sig) {
   (void)sig;
   running = 0;
}

void write_pidfile(void) {
   FILE *f = fopen(PID_FILE, "w");
   if (f) {
      fprintf(f, "%d\n", getpid());
      fclose(f);
   } else {
      syslog(LOG_ERR, "Failed to write PID file: %s", strerror(errno));
   }
}

void write_status_file(void) {
   FILE *f = fopen(STATUS_FILE, "w");
   if (!f) {
      syslog(LOG_ERR, "Failed to write status file: %s", strerror(errno));
      return;
   }
   fprintf(f, "version=%s\n", SYSLOGD_VERSION);
   fprintf(f, "pid=%d\n", getpid());
   fprintf(f, "port=%d\n", syslog_port);
   fprintf(f, "logfile=%s\n", log_file);
   fclose(f);
}

void rotate_log_if_needed(const char *filename) {
   struct stat st;
   if (stat(filename, &st) != 0 || st.st_size < max_log_size) {
      return;
   }

   /* Delete the oldest file beyond the retention window. */
   char oldest[600];
   snprintf(oldest, sizeof(oldest), "%s.%d", filename, max_log_files);
   unlink(oldest);

   /* Shift files down: .i -> .i+1, from newest to oldest. */
   for (int nI = max_log_files - 1; nI >= 1; nI--) {
      char szFrom[600], szTo[600];
      snprintf(szFrom, sizeof(szFrom), "%s.%d", filename, nI);
      snprintf(szTo, sizeof(szTo), "%s.%d", filename, nI + 1);
      if (rename(szFrom, szTo) != 0 && errno != ENOENT) {
         syslog(LOG_ERR, "Failed to shift log file %s: %s", szFrom, strerror(errno));
      }
   }

   /* Move the current file to .1 and start a fresh log. */
   char szFirst[600];
   snprintf(szFirst, sizeof(szFirst), "%s.1", filename);
   if (rename(filename, szFirst) == 0) {
      syslog(LOG_INFO, "Rotated log file -> %s", szFirst);
   } else {
      syslog(LOG_ERR, "Failed to rotate log file: %s", strerror(errno));
   }
}

// Detect a complete RFC 5424 message: <PRI>1 <TIMESTAMP> ...
// Such messages already carry their own TIMESTAMP/HOSTNAME/APP-NAME/PROCID/MSGID/SD,
// so they are passed through unchanged instead of being re-wrapped.
static int is_rfc5424_raw(const char *p) {
   if (!p || *p != '<') return 0;
   p++;
   if (!isdigit((unsigned char)*p)) return 0;
   while (isdigit((unsigned char)*p)) p++;
   if (*p != '>') return 0;
   p++;
   if (*p != '1') return 0;   // VERSION is 1
   p++;
   if (*p != ' ') return 0;
   return 1;
}

void write_log(int pri, const char *msg, const char *raw,
               const struct sockaddr_in *client) {
   FILE *f;

   rotate_log_if_needed(log_file);

   f = fopen(log_file, "a");
   if (!f) {
      syslog(LOG_ERR, "Failed to open log file: %s", strerror(errno));
      return;
   }

   char line[BUFFER_SIZE * 2];
   size_t n = 0;

   if (is_rfc5424_raw(raw)) {
      // Already a complete RFC 5424 message: write it through unchanged,
      // preserving the message's own TIMESTAMP/HOSTNAME/APP-NAME/PROCID/MSGID/SD/MSG.
      const char *p;
      for (p = raw; *p && n + 1 < sizeof(line); p++) {
         if (*p == '\r' || *p == '\n') line[n++] = ' ';
         else line[n++] = *p;
      }
      line[n] = '\0';
   } else {
      // Simple <PRI>msg: wrap it into an RFC 5424 line using our receive time.
      // RFC 3339 timestamp in UTC with milliseconds.
      struct timeval tv;
      gettimeofday(&tv, NULL);
      char timestr[64];
      strftime(timestr, sizeof(timestr), "%Y-%m-%dT%H:%M:%S", gmtime(&tv.tv_sec));
      size_t nTs = strlen(timestr);
      snprintf(timestr + nTs, sizeof(timestr) - nTs, ".%03ldZ", (long)(tv.tv_usec / 1000));

      // Resolve hostname (RFC 5424 HOSTNAME, no padding).
      char host[NI_MAXHOST];
      int res = getnameinfo((struct sockaddr *)client, sizeof(*client),
                            host, sizeof(host), NULL, 0, NI_NAMEREQD);
      if (res != 0) {
         // Fallback to IP address if hostname cannot be resolved
         strncpy(host, inet_ntoa(client->sin_addr), sizeof(host));
         host[sizeof(host) - 1] = '\0';
      } else {
         // Only use the first part of the domain, limit to the host label
         char short_host[256];
         snprintf(short_host, sizeof(short_host), "%s", host);
         char *dot = strchr(short_host, '.');
         if (dot) *dot = '\0';
         strncpy(host, short_host, sizeof(host));
         host[sizeof(host) - 1] = '\0';
      }

      // RFC 5424: <PRI>VERSION TIMESTAMP HOSTNAME APP-NAME PROCID MSGID SD MSG
      int r = snprintf(line, sizeof(line), "<%d>1 %s %s - - - - ", pri, timestr, host);
      if (r > 0) n = (size_t)r;

      // Sanitize the message: MSG may not contain a line separator.
      const char *p;
      for (p = msg; *p && n + 1 < sizeof(line); p++) {
         if (*p == '\r' || *p == '\n') line[n++] = ' ';
         else line[n++] = *p;
      }
      line[n] = '\0';
   }

   fprintf(f, "%s\n", line);

   fclose(f);
}

void parse_syslog_message(const char *msg, char *out_fac, char *out_sev, int *out_pri, char *out_text) {
   int pri = -1;
   const char *p = msg;

   if (*p == '<') {
      pri = atoi(p + 1);
      const char *end = strchr(p, '>');
      if (end) {
         p = end + 1;

         int facility = pri / 8;
         int severity = pri % 8;

         if (facility >= 0 && facility < (int)(sizeof(facility_names) / sizeof(facility_names[0]))) {
            strcpy(out_fac, facility_names[facility]);
         } else {
            strcpy(out_fac, "unknown");
         }

         if (severity >= 0 && severity < (int)(sizeof(severity_names) / sizeof(severity_names[0]))) {
            strcpy(out_sev, severity_names[severity]);
         } else {
            strcpy(out_sev, "unknown");
         }

         *out_pri = pri;
         strncpy(out_text, p, BUFFER_SIZE - 1);
         out_text[BUFFER_SIZE - 1] = '\0';
         return;
      }
   }

   strcpy(out_fac, "unknown");
   strcpy(out_sev, "unknown");
   *out_pri = -1;
   strncpy(out_text, msg, BUFFER_SIZE - 1);
   out_text[BUFFER_SIZE - 1] = '\0';
}

static void process_message(const char *message, const struct sockaddr_in *client) {
   char fac[32], sev[32], text[BUFFER_SIZE];
   int pri;

   parse_syslog_message(message, fac, sev, &pri, text);
   write_log(pri, text, message, client);

   if (!run_as_daemon) {
      printf("[%s:%d] %s.%s: %s\n",
             inet_ntoa(client->sin_addr),
             ntohs(client->sin_port),
             fac, sev, text);
      fflush(stdout);
   }
}

static void close_tcp_client(TcpClient *client) {
   close(client->nFd);
   client->nFd = -1;
   client->nLength = 0;
}

static int has_incomplete_octet_frame(const TcpClient *client) {
   if (client->nLength == 0
       || !isdigit((unsigned char)client->szBuffer[0])) {
      return 0;
   }

   size_t nPrefixLength = 0;
   while (nPrefixLength < client->nLength
          && isdigit((unsigned char)client->szBuffer[nPrefixLength])) {
      nPrefixLength++;
   }

   return nPrefixLength == client->nLength
          || client->szBuffer[nPrefixLength] == ' ';
}

static int process_tcp_buffer(TcpClient *client) {
   while (client->nLength > 0) {
      size_t nFrameStart = 0;
      size_t nFrameLength = 0;
      size_t nConsumed = 0;
      int bOctetCounted = 0;

      if (isdigit((unsigned char)client->szBuffer[0])) {
         size_t nPrefixLength = 0;
         size_t nValue = 0;

         while (nPrefixLength < client->nLength
                && isdigit((unsigned char)client->szBuffer[nPrefixLength])) {
            if (nValue > (BUFFER_SIZE - 1) / 10) return -1;
            nValue = nValue * 10
                     + (size_t)(client->szBuffer[nPrefixLength] - '0');
            nPrefixLength++;
         }

         if (nPrefixLength == client->nLength) return 0;
         if (client->szBuffer[nPrefixLength] == ' ') {
            if (nValue == 0 || nValue >= BUFFER_SIZE) return -1;
            bOctetCounted = 1;
            nFrameStart = nPrefixLength + 1;
            nFrameLength = nValue;
            nConsumed = nFrameStart + nFrameLength;
            if (client->nLength < nConsumed) return 0;
         }
      }

      if (!bOctetCounted) {
         char *newline = memchr(client->szBuffer, '\n', client->nLength);
         if (!newline) {
            if (client->nLength >= sizeof(client->szBuffer) - 1) return -1;
            return 0;
         }
         nFrameLength = (size_t)(newline - client->szBuffer);
         nConsumed = nFrameLength + 1;
         if (nFrameLength > 0 && client->szBuffer[nFrameLength - 1] == '\r') {
            nFrameLength--;
         }
      }

      if (nFrameLength >= BUFFER_SIZE) return -1;

      char message[BUFFER_SIZE];
      memcpy(message, client->szBuffer + nFrameStart, nFrameLength);
      message[nFrameLength] = '\0';
      process_message(message, &client->addr);

      memmove(client->szBuffer, client->szBuffer + nConsumed,
              client->nLength - nConsumed);
      client->nLength -= nConsumed;
   }

   return 0;
}

void daemonize(void) {
   pid_t pid = fork();
   if (pid < 0) exit(EXIT_FAILURE);
   if (pid > 0) exit(EXIT_SUCCESS);

   if (setsid() < 0) exit(EXIT_FAILURE);

   signal(SIGCHLD, SIG_IGN);
   signal(SIGHUP, SIG_IGN);

   pid = fork();
   if (pid < 0) exit(EXIT_FAILURE);
   if (pid > 0) exit(EXIT_SUCCESS);

   umask(0);
   chdir("/");

   for (int fd = sysconf(_SC_OPEN_MAX); fd >= 0; fd--) {
      close(fd);
   }

   int fd0 = open("/dev/null", O_RDWR);
   dup2(fd0, STDIN_FILENO);
   dup2(fd0, STDOUT_FILENO);
   dup2(fd0, STDERR_FILENO);
}

void read_env_config(void) {
   const char *szEnv;

   szEnv = getenv(ENV_SYSLOGD_PORT);
   if (szEnv && szEnv[0] != '\0') {
      int nValue = atoi(szEnv);
      if (nValue > 0) syslog_port = nValue;
   }

   szEnv = getenv(ENV_SYSLOGD_LOG_FILE);
   if (szEnv && szEnv[0] != '\0') {
      strncpy(log_file, szEnv, sizeof(log_file) - 1);
      log_file[sizeof(log_file) - 1] = '\0';
   }

   szEnv = getenv(ENV_SYSLOGD_MAX_LOG_SIZE);
   if (szEnv && szEnv[0] != '\0') {
      long long llValue = atoll(szEnv);
      if (llValue > 0) max_log_size = llValue;
   }

   szEnv = getenv(ENV_SYSLOGD_MAX_LOG_FILES);
   if (szEnv && szEnv[0] != '\0') {
      int nValue = atoi(szEnv);
      if (nValue > 0) max_log_files = nValue;
   }
}

void usage(const char *prog) {
   fprintf(stderr, "Usage: %s [-p port] [-l logfile] [-d] [-V]\n", prog);
   exit(EXIT_FAILURE);
}

int main(int argc, char *argv[]) {
   read_env_config();

   int opt;
   while ((opt = getopt(argc, argv, "p:l:dV")) != -1) {
      switch (opt) {
         case 'V':
            printf("syslogd %s\n", SYSLOGD_VERSION);
            exit(EXIT_SUCCESS);
         case 'p':
            syslog_port = atoi(optarg);
            break;
         case 'l':
            strncpy(log_file, optarg, sizeof(log_file) - 1);
            log_file[sizeof(log_file) - 1] = '\0';
            break;
         case 'd':
            run_as_daemon = 1;
            break;
         default:
            usage(argv[0]);
      }
   }

   openlog("custom_syslogd", LOG_PID, LOG_DAEMON);

   if (run_as_daemon) {
      daemonize();
      write_pidfile();
   }
   write_status_file();

   signal(SIGTERM, handle_signal);
   signal(SIGINT, handle_signal);

   syslog(LOG_INFO, "Custom syslog server v%s started (port=%d, logfile=%s, daemon=%s, max_log_size=%lld, max_log_files=%d)",
          SYSLOGD_VERSION, syslog_port, log_file, run_as_daemon ? "yes" : "no",
          max_log_size, max_log_files);

   int udp_fd = -1, tcp_fd = -1;
   struct sockaddr_in server_addr;
   char buffer[BUFFER_SIZE];
   TcpClient clients[MAX_TCP_CLIENTS];

   for (int nI = 0; nI < MAX_TCP_CLIENTS; nI++) {
      clients[nI].nFd = -1;
      clients[nI].nLength = 0;
   }

   if ((udp_fd = socket(AF_INET, SOCK_DGRAM, 0)) < 0) {
      syslog(LOG_ERR, "UDP socket creation failed: %s", strerror(errno));
      exit(EXIT_FAILURE);
   }

   if ((tcp_fd = socket(AF_INET, SOCK_STREAM, 0)) < 0) {
      syslog(LOG_ERR, "TCP socket creation failed: %s", strerror(errno));
      close(udp_fd);
      exit(EXIT_FAILURE);
   }

   memset(&server_addr, 0, sizeof(server_addr));
   server_addr.sin_family = AF_INET;
   server_addr.sin_addr.s_addr = INADDR_ANY;
   server_addr.sin_port = htons(syslog_port);

   int nReuse = 1;
   setsockopt(tcp_fd, SOL_SOCKET, SO_REUSEADDR, &nReuse, sizeof(nReuse));

   if (bind(udp_fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
      syslog(LOG_ERR, "UDP bind failed: %s", strerror(errno));
      close(udp_fd);
      close(tcp_fd);
      exit(EXIT_FAILURE);
   }

   if (bind(tcp_fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
      syslog(LOG_ERR, "TCP bind failed: %s", strerror(errno));
      close(udp_fd);
      close(tcp_fd);
      exit(EXIT_FAILURE);
   }

   if (listen(tcp_fd, 16) < 0) {
      syslog(LOG_ERR, "TCP listen failed: %s", strerror(errno));
      close(udp_fd);
      close(tcp_fd);
      exit(EXIT_FAILURE);
   }

   while (running) {
      struct pollfd fds[2 + MAX_TCP_CLIENTS];
      int nClientPollIndex[MAX_TCP_CLIENTS];
      int nFdCount = 0;

      for (int nI = 0; nI < MAX_TCP_CLIENTS; nI++) {
         nClientPollIndex[nI] = -1;
      }

      fds[nFdCount].fd = udp_fd;
      fds[nFdCount].events = POLLIN;
      fds[nFdCount++].revents = 0;
      fds[nFdCount].fd = tcp_fd;
      fds[nFdCount].events = POLLIN;
      fds[nFdCount++].revents = 0;

      for (int nI = 0; nI < MAX_TCP_CLIENTS; nI++) {
         if (clients[nI].nFd >= 0) {
            nClientPollIndex[nI] = nFdCount;
            fds[nFdCount].fd = clients[nI].nFd;
            fds[nFdCount].events = POLLIN;
            fds[nFdCount++].revents = 0;
         }
      }

      int nReady = poll(fds, (nfds_t)nFdCount, 500);
      if (nReady < 0) {
         if (errno == EINTR) continue;
         syslog(LOG_ERR, "poll failed: %s", strerror(errno));
         break;
      }
      if (nReady == 0) continue;

      if (fds[0].revents & POLLIN) {
         struct sockaddr_in client_addr;
         socklen_t addr_len = sizeof(client_addr);
         ssize_t len = recvfrom(udp_fd, buffer, BUFFER_SIZE - 1, 0,
                                (struct sockaddr *)&client_addr, &addr_len);
         if (len < 0) {
            if (errno != EINTR) {
               syslog(LOG_ERR, "UDP recvfrom failed: %s", strerror(errno));
            }
         } else {
            buffer[len] = '\0';
            process_message(buffer, &client_addr);
         }
      }

      if (fds[1].revents & POLLIN) {
         struct sockaddr_in client_addr;
         socklen_t addr_len = sizeof(client_addr);
         int nClientFd = accept(tcp_fd, (struct sockaddr *)&client_addr,
                                &addr_len);
         if (nClientFd >= 0) {
            int nIndex = -1;
            for (int nI = 0; nI < MAX_TCP_CLIENTS; nI++) {
               if (clients[nI].nFd < 0) {
                  nIndex = nI;
                  break;
               }
            }

            if (nIndex < 0) {
               close(nClientFd);
               syslog(LOG_WARNING, "Too many TCP clients; connection rejected");
            } else {
               clients[nIndex].nFd = nClientFd;
               clients[nIndex].addr = client_addr;
               clients[nIndex].nLength = 0;
            }
         } else if (errno != EINTR) {
            syslog(LOG_ERR, "TCP accept failed: %s", strerror(errno));
         }
      }

      for (int nI = 0; nI < MAX_TCP_CLIENTS; nI++) {
         int nPollIndex = nClientPollIndex[nI];
         if (nPollIndex < 0) continue;

         struct pollfd *pFd = &fds[nPollIndex];
         if (pFd->revents & POLLNVAL) {
            close_tcp_client(&clients[nI]);
            continue;
         }
         if (!(pFd->revents & (POLLIN | POLLHUP | POLLERR))) continue;

         char input[BUFFER_SIZE];
         ssize_t nReceived = recv(clients[nI].nFd, input, sizeof(input), 0);
         if (nReceived > 0) {
            if ((size_t)nReceived
                > sizeof(clients[nI].szBuffer) - clients[nI].nLength) {
               close_tcp_client(&clients[nI]);
               continue;
            }
            memcpy(clients[nI].szBuffer + clients[nI].nLength, input,
                   (size_t)nReceived);
            clients[nI].nLength += (size_t)nReceived;
            if (process_tcp_buffer(&clients[nI]) < 0) {
               close_tcp_client(&clients[nI]);
            }
         } else if (nReceived == 0) {
            if (clients[nI].nLength > 0
                && !has_incomplete_octet_frame(&clients[nI])) {
               char message[BUFFER_SIZE];
               size_t nLength = clients[nI].nLength;
               if (nLength >= sizeof(message)) nLength = sizeof(message) - 1;
               memcpy(message, clients[nI].szBuffer, nLength);
               if (nLength > 0 && message[nLength - 1] == '\r') nLength--;
               message[nLength] = '\0';
               process_message(message, &clients[nI].addr);
            }
            close_tcp_client(&clients[nI]);
         } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
            close_tcp_client(&clients[nI]);
         }
      }
   }

   syslog(LOG_INFO, "Custom syslog server shutting down");
   for (int nI = 0; nI < MAX_TCP_CLIENTS; nI++) {
      if (clients[nI].nFd >= 0) close_tcp_client(&clients[nI]);
   }
   close(tcp_fd);
   close(udp_fd);
   if (run_as_daemon) unlink(PID_FILE);
   unlink(STATUS_FILE);
   closelog();
   return 0;
}
