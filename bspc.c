#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static bool resolve_socket_path(char *out, size_t out_size)
{
    if (out == NULL || out_size == 0) {
        return false;
    }
    out[0] = '\0';
    const char *override = getenv("BSPM_SOCKET");
    if (override != NULL && override[0] != '\0') {
        int n = snprintf(out, out_size, "%s", override);
        return n > 0 && (size_t)n < out_size;
    }
    const char *home = getenv("HOME");
    if (home == NULL || home[0] == '\0') {
        return false;
    }
    int n = snprintf(out, out_size,
                     "%s/Library/Application Support/bspm/bspm.socket",
                     home);
    return n > 0 && (size_t)n < out_size;
}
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
    if (strcmp(argv[1], "query") == 0) {
        if (argc != 3 ||
            (strcmp(argv[2], "-d") != 0 &&
             strcmp(argv[2], "-D") != 0 &&
             strcmp(argv[2], "-s") != 0)) {
            fputs("usage: bspc query -d|-D|-s\n", stderr);
            return 1;
        }
    } else if (strcmp(argv[1], "subscribe") == 0) {
        if (argc != 2) {
            fputs("usage: bspc subscribe\n", stderr);
            return 1;
        }
    } else if (strcmp(argv[1], "rule") == 0) {
        static const char *rule_usage =
            "usage: bspc rule -a <target> [state=floating|tiled|ignore] "
            "[desktop=1..9] [title=<substr>]\n"
            "       bspc rule -r <target|all>\n"
            "       bspc rule -l\n";
        if (argc < 3) {
            fputs(rule_usage, stderr);
            return 1;
        }
        if (strcmp(argv[2], "-a") == 0) {
            if (argc < 4) {
                fputs(rule_usage, stderr);
                return 1;
            }
            bool has_target = false;
            bool attrs_started = false;
            for (int i = 3; i < argc; i++) {
                const char *arg = argv[i];
                if (strncmp(arg, "state=", 6) == 0) {
                    attrs_started = true;
                    const char *value = arg + 6;
                    if (strcmp(value, "floating") != 0 &&
                        strcmp(value, "tiled") != 0 &&
                        strcmp(value, "ignore") != 0) {
                        fputs(rule_usage, stderr);
                        return 1;
                    }
                } else if (strncmp(arg, "desktop=", 8) == 0) {
                    attrs_started = true;
                    const char *value = arg + 8;
                    if (value[0] < '1' || value[0] > '9' || value[1] != '\0') {
                        fputs(rule_usage, stderr);
                        return 1;
                    }
                } else if (strncmp(arg, "title=", 6) == 0) {
                    attrs_started = true;
                } else if (attrs_started) {
                    fputs(rule_usage, stderr);
                    return 1;
                } else {
                    has_target = true;
                }
            }
            if (!has_target) {
                fputs(rule_usage, stderr);
                return 1;
            }
        } else if (strcmp(argv[2], "-r") == 0) {
            if (argc < 4) {
                fputs(rule_usage, stderr);
                return 1;
            }
        } else if (strcmp(argv[2], "-l") == 0) {
            if (argc != 3) {
                fputs(rule_usage, stderr);
                return 1;
            }
        } else {
            fputs(rule_usage, stderr);
            return 1;
        }
    } else if (strcmp(argv[1], "node") == 0) {
        static const char *node_resize_usage =
            "usage: bspc node -z <top|bottom|left|right> <dx> <dy>\n";
        if (argc >= 3 && strcmp(argv[2], "-z") == 0) {
            if (argc != 6 ||
                (strcmp(argv[3], "top") != 0 &&
                 strcmp(argv[3], "bottom") != 0 &&
                 strcmp(argv[3], "left") != 0 &&
                 strcmp(argv[3], "right") != 0)) {
                fputs(node_resize_usage, stderr);
                return 1;
            }
        }
    } else if (strcmp(argv[1], "config") == 0) {
        static const char *config_usage =
            "usage: bspc config <key> [value]\n"
            "       bspc config park_corner "
            "[bottom-right|bottom-left|outer-right|outer-left]\n"
            "       bspc config park_display [0..16]\n";
        if (argc < 3) {
            fputs(config_usage, stderr);
            return 1;
        }
        if (strcmp(argv[2], "park_corner") == 0) {
            if (argc > 4) {
                fputs(config_usage, stderr);
                return 1;
            }
            if (argc == 4 &&
                strcmp(argv[3], "bottom-right") != 0 &&
                strcmp(argv[3], "bottom-left") != 0 &&
                strcmp(argv[3], "outer-right") != 0 &&
                strcmp(argv[3], "outer-left") != 0) {
                fputs(config_usage, stderr);
                return 1;
            }
        } else if (strcmp(argv[2], "park_display") == 0) {
            if (argc > 4) {
                fputs(config_usage, stderr);
                return 1;
            }
            if (argc == 4) {
                const char *value = argv[3];
                if (*value == '\0') {
                    fputs(config_usage, stderr);
                    return 1;
                }
                int parsed = 0;
                for (const char *p = value; *p != '\0'; p++) {
                    if (*p < '0' || *p > '9') {
                        fputs(config_usage, stderr);
                        return 1;
                    }
                    parsed = parsed * 10 + (*p - '0');
                    if (parsed > 16) {
                        fputs(config_usage, stderr);
                        return 1;
                    }
                }
            }
        }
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
    if (!resolve_socket_path(address.sun_path, sizeof(address.sun_path))) {
        fprintf(stderr, "bspc: socket path is unset or exceeds %zu bytes\n",
                sizeof(address.sun_path) - 1);
        close(fd);
        return 1;
    }
    address.sun_len = (uint8_t)SUN_LEN(&address);
    socklen_t address_length = (socklen_t)SUN_LEN(&address);

    if (connect(fd, (struct sockaddr *)&address, address_length) != 0) {
        fprintf(stderr, "bspc: cannot connect to %s: %s\n",
                address.sun_path, strerror(errno));
        close(fd);
        return 1;
    }

    if (!send_all(fd, command, used)) {
        fprintf(stderr, "bspc: send failed: %s\n", strerror(errno));
        close(fd);
        return 1;
    }

    char buffer[1024];
    char prefix[5];
    size_t prefix_len = 0;
    bool is_error = false;
    bool prefix_checked = false;
    for (;;) {
        ssize_t received = read(fd, buffer, sizeof(buffer));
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
        if (!prefix_checked) {
            size_t take = (size_t)received;
            size_t need = 4 - prefix_len;
            if (take > need) {
                take = need;
            }
            memcpy(prefix + prefix_len, buffer, take);
            prefix_len += take;
            if (prefix_len == 4) {
                prefix[4] = '\0';
                is_error = (strcmp(prefix, "err:") == 0);
                prefix_checked = true;
            }
        }
        if (fwrite(buffer, 1, (size_t)received, stdout) != (size_t)received) {
            close(fd);
            return 1;
        }
        (void)fflush(stdout);
    }

    close(fd);
    return is_error ? 1 : 0;
}
