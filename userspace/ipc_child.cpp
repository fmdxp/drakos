#include <stdint.h>
#include "ipc.h"
#include "stdlib.h"
#include "unistd.h"

int main(int argc, char** argv) {
    int endpoint = ipc_take_inherited_endpoint();
    if (endpoint < 0) return 10;
    if (ipc_take_inherited_endpoint() != -2) return 19;
    if (ipc_shutdown(endpoint) != -9) return 18; // inherited handles lack ADMIN

    bool block = argc > 1 && argv[1][0] == 'b';
    const uint8_t ping[] = {'p', 'i', 'n', 'g'};
    const uint8_t pong[] = {'p', 'o', 'n', 'g'};
    const uint8_t ready[] = {'r', 'e', 'a', 'd', 'y'};
    uint8_t message[IPC_MAX_MESSAGE_SIZE];
    size_t size = 0;

    if (block) {
        if (ipc_send(endpoint, ready, sizeof(ready)) != 0) return 11;
        sleep(1);
        (void)ipc_receive(endpoint, message, sizeof(message), &size);
        return 12;
    }

    if (ipc_send(endpoint, ready, sizeof(ready)) != 0) return 17;
    sleep(1);
    ssize_t ping_size = ipc_receive(endpoint, message, sizeof(message), &size);
    if (ping_size != 4 || size != 4) return 13;
    for (size_t i = 0; i < sizeof(ping); ++i)
        if (message[i] != ping[i]) return 14;
    if (ipc_send(endpoint, pong, sizeof(pong)) != 0) return 15;
    if (ipc_close(endpoint) != 0) return 16;
    return 0;
}
