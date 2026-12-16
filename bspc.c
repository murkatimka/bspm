#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define SOCKET_PATH "/tmp/bspm.socket"
#define COMMAND_MAX 1024

static bool send_all(int fd, const char *data, size_t length)
{
    while (length > 0) {
        ssize_t sent = send(fd, data, length, 0);
        if (sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (sent == 0) {
            return false;
        }
        data += sent;
        length -= (size_t)sent;
    }
    return true;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fputs("usage: bspc <command> [args...]\n", stderr);
        return 1;
    }

    char command[COMMAND_MAX];
    size_t used = 0;
    for (int i = 1; i < argc; i++) {
        size_t length = strlen(argv[i]);
        size_t separator = (i > 1) ? 1 : 0;
        if (used + separator + length + 2 > sizeof(command)) {
            fputs("bspc: command too long\n", stderr);
            return 1;
        }
        if (separator != 0) {
            command[used++] = ' ';
        }
        memcpy(command + used, argv[i], length);
        used += length;
    }
    command[used++] = '\n';
    command[used] = '\0';

    (void)signal(SIGPIPE, SIG_IGN);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        fprintf(stderr, "bspc: socket failed: %s\n", strerror(errno));
        return 1;
    }

    struct sockaddr_un address;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    snprintf(address.sun_path, sizeof(address.sun_path), "%s", SOCKET_PATH);

    if (connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
        fprintf(stderr, "bspc: cannot connect to %s: %s\n", SOCKET_PATH, strerror(errno));
        close(fd);
        return 1;
    }

    if (!send_all(fd, command, used)) {
        fprintf(stderr, "bspc: send failed: %s\n", strerror(errno));
        close(fd);
        return 1;
    }

    char buffer[1024];
    for (;;) {
        ssize_t received = recv(fd, buffer, sizeof(buffer), 0);
        if (received < 0) {
            if (errno == EINTR) {
                continue;
            }
            fprintf(stderr, "bspc: receive failed: %s\n", strerror(errno));
            close(fd);
            return 1;
        }
        if (received == 0) {
            break;
        }
        if (fwrite(buffer, 1, (size_t)received, stdout) != (size_t)received) {
            close(fd);
            return 1;
        }
    }

    close(fd);
    return 0;
}
