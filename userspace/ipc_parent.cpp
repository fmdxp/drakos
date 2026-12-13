#include <stdint.h>
#include "ipc.h"
#include "stdlib.h"
#include "unistd.h"

static int fail(const char* reason) {
    write(1, "IPC_USERSPACE_FAIL: ", 20);
    size_t length = 0;
    while (reason[length]) ++length;
    write(1, reason, length);
    write(1, "\n", 1);
    return 1;
}

static bool same(const uint8_t* actual, const uint8_t* expected, size_t size) {
    for (size_t i = 0; i < size; ++i)
        if (actual[i] != expected[i]) return false;
    return true;
}

int main() {
    int endpoint = ipc_endpoint_create();
    if (endpoint < 0) return fail("endpoint create");

    uint8_t max_message[IPC_MAX_MESSAGE_SIZE];
    uint8_t received[IPC_MAX_MESSAGE_SIZE];
    for (size_t i = 0; i < sizeof(max_message); ++i)
        max_message[i] = static_cast<uint8_t>(i ^ 0xA5);
    if (ipc_send(endpoint, max_message, sizeof(max_message)) != 0)
        return fail("maximum message send");
    size_t received_size = 0;
    if (ipc_receive(endpoint, received, sizeof(received), &received_size) !=
            static_cast<ssize_t>(sizeof(max_message)) ||
        received_size != sizeof(max_message) ||
        !same(received, max_message, sizeof(max_message)))
        return fail("maximum message receive");

    const uint8_t fifo_a[] = {'A'};
    const uint8_t fifo_b[] = {'B'};
    if (ipc_send(endpoint, fifo_a, sizeof(fifo_a)) != 0 ||
        ipc_send(endpoint, fifo_b, sizeof(fifo_b)) != 0)
        return fail("FIFO enqueue");
    if (ipc_receive(endpoint, received, sizeof(received), &received_size) != 1 ||
        received[0] != 'A' ||
        ipc_receive(endpoint, received, sizeof(received), &received_size) != 1 ||
        received[0] != 'B')
        return fail("FIFO order");

    if (ipc_send(endpoint, fifo_a, IPC_MAX_MESSAGE_SIZE + 1) != -90)
        return fail("oversize validation");
    if (ipc_receive(endpoint, received, IPC_MAX_MESSAGE_SIZE + 1, &received_size) != -22)
        return fail("capacity validation");
    if (ipc_send(endpoint, reinterpret_cast<const void*>(0x1000), 1) != -14)
        return fail("send pointer validation");
    if (ipc_send(0x7FFFFFFF, fifo_a, 1) != -9)
        return fail("invalid handle validation");

    const uint8_t short_test[] = {'s', 'i', 'z', 'e'};
    if (ipc_send(endpoint, short_test, sizeof(short_test)) != 0)
        return fail("short buffer setup");
    received_size = 0;
    if (ipc_receive(endpoint, received, 2, &received_size) != -90 ||
        received_size != sizeof(short_test))
        return fail("short buffer result");
    if (ipc_receive(endpoint, reinterpret_cast<void*>(0x1000), 4, &received_size) != -14)
        return fail("receive pointer validation");
    if (ipc_receive(endpoint, received, 4, reinterpret_cast<size_t*>(0x1000)) != -14)
        return fail("receive size pointer validation");
    if (ipc_receive(endpoint, received, sizeof(received), &received_size) != 4 ||
        !same(received, short_test, sizeof(short_test)))
        return fail("failed receive preserves queued message");

    const char* child_argv[] = {"/sata/ipcchd.elf", nullptr};
    if (spawn_with_ipc("/sata/ipcchd.elf", child_argv, nullptr, 0x7FFFFFFF) != -9)
        return fail("invalid transfer handle");
    int64_t child_pid = spawn_with_ipc("/sata/ipcchd.elf", child_argv, nullptr, endpoint);
    if (child_pid < 0) return fail("spawn with endpoint");
    const uint8_t ping[] = {'p', 'i', 'n', 'g'};
    const uint8_t pong[] = {'p', 'o', 'n', 'g'};
    const uint8_t ready[] = {'r', 'e', 'a', 'd', 'y'};
    if (ipc_receive(endpoint, received, sizeof(received), &received_size) != 5 ||
        received_size != sizeof(ready) || !same(received, ready, sizeof(ready)))
        return fail("child ready");
    sleep(2); // let the child enter its blocking receive before we enqueue ping
    if (ipc_send(endpoint, ping, sizeof(ping)) != 0)
        return fail("send to independent process");
    sleep(1); // let the child's blocked receiver consume ping and queue pong
    ssize_t reply_size = ipc_receive(endpoint, received, sizeof(received), &received_size);
    if (reply_size != 4) return fail("reply byte count");
    if (same(received, ping, sizeof(ping)))
        return fail("parent consumed its own request");
    if (received_size != sizeof(pong) || !same(received, pong, sizeof(pong)))
        return fail("reply contents");
    int32_t child_status = -1;
    if (waitpid(child_pid, &child_status) != child_pid || child_status != 0)
        return fail("child wait and cleanup");
    if (ipc_send(endpoint, fifo_a, sizeof(fifo_a)) != 0 ||
        ipc_receive(endpoint, received, sizeof(received), &received_size) != 1 ||
        received[0] != 'A')
        return fail("child handle close leaves parent handle usable");

    const char* blocked_argv[] = {"/sata/ipcchd.elf", "block", nullptr};
    int64_t blocked_pid = spawn_with_ipc("/sata/ipcchd.elf", blocked_argv,
                                         nullptr, endpoint);
    if (blocked_pid < 0) return fail("spawn blocking child");
    if (ipc_receive(endpoint, received, sizeof(received), &received_size) != 5 ||
        received_size != sizeof(ready) || !same(received, ready, sizeof(ready)))
        return fail("blocking child ready");
    sleep(2);
    if (terminate(blocked_pid, 77) != 0)
        return fail("terminate blocked child");
    int32_t blocked_status = -1;
    if (waitpid(blocked_pid, &blocked_status) != blocked_pid || blocked_status != 77)
        return fail("blocked child cleanup");

    if (ipc_shutdown(endpoint) != 0 || ipc_shutdown(endpoint) != -114 ||
        ipc_send(endpoint, ping, sizeof(ping)) != -32)
        return fail("endpoint shutdown");
    if (ipc_close(endpoint) != 0) return fail("local handle close");

    write(1, "IPC_USERSPACE_PASS\n", 19);
    return 0;
}
