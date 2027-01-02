#include "probe_support.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

// Resolves with Bionic and connects the way engines do: nonblocking connect, poll, SO_ERROR.
// The reply is a JSON object holding raw return codes, the Java side judges them.
JNIEXPORT jstring JNICALL Java_org_ogplay_probe_NativeProbe_connectHost(JNIEnv* env, jclass type, jstring name,
                                                                        jint port, jint timeout_ms) {
    (void)type;
    const char* host = (*env)->GetStringUTFChars(env, name, NULL);
    if (host == NULL) return NULL;
    char service[16];
    snprintf(service, sizeof(service), "%d", (int)port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* found = NULL;
    const int resolved = getaddrinfo(host, service, &hints, &found);
    (*env)->ReleaseStringUTFChars(env, name, host);

    char address[INET_ADDRSTRLEN] = "";
    int started = -1;
    int polled = -1;
    int result = -1;
    if (resolved == 0 && found != NULL) {
        inet_ntop(AF_INET, &((struct sockaddr_in*)found->ai_addr)->sin_addr, address, sizeof(address));
        const int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (fd < 0) {
            started = errno;
        } else {
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
            started = connect(fd, found->ai_addr, found->ai_addrlen) == 0 ? 0 : errno;
            result = started;
            if (started == EINPROGRESS) {
                struct pollfd item = {fd, POLLOUT, 0};
                polled = poll(&item, 1, timeout_ms);
                socklen_t size = sizeof(result);
                if (polled <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &result, &size) != 0) result = ETIMEDOUT;
            }
            close(fd);
        }
    }
    if (found != NULL) freeaddrinfo(found);

    char reply[256];
    snprintf(reply, sizeof(reply),
             "{\"getaddrinfo\":%d,\"address\":\"%s\",\"connect_errno\":%d,\"poll\":%d,\"result_errno\":%d}", resolved,
             address, started, polled, result);
    return (*env)->NewStringUTF(env, reply);
}
