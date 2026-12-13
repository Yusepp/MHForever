// A deliberately slow loopback relay. Check wire bytes independently of the
// client encoder, including successful sends that finish between game polls.
#include "adhoc_sockets.hpp"
#include "check.hpp"

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <thread>

using namespace mhf::psp::adhoc;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {
bool eventually(auto predicate) {
    const auto end = Clock::now() + 4s;
    do {
        if (predicate()) return true;
        std::this_thread::sleep_for(2ms);
    } while (Clock::now() < end);
    return false;
}

int login(int server, int type) {
    const int fd = accept(server, nullptr, nullptr);
    std::array<unsigned char, 24> init{};
    MHF_CHECK(fd >= 0);
    MHF_CHECK(recv(fd, init.data(), init.size(), MSG_WAITALL) == 24);
    MHF_CHECK(init[0] == type);
    return fd;
}
} // namespace

int main() {
    const int server = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const int window = 32768;
    MHF_CHECK(setsockopt(server, SOL_SOCKET, SO_RCVBUF, &window, sizeof(window)) == 0);
    MHF_CHECK(bind(server, reinterpret_cast<sockaddr *>(&local), sizeof(local)) == 0);
    socklen_t size = sizeof(local);
    MHF_CHECK(getsockname(server, reinterpret_cast<sockaddr *>(&local), &size) == 0);
    MHF_CHECK(listen(server, 4) == 0);
    const Mac peer{2, 1, 2, 3, 4, 5};
    Sockets net({"127.0.0.1", ntohs(local.sin_port), {2, 6, 7, 8, 9, 10}});
    const int stream = static_cast<int>(net.ptp_open(1000, peer, 2000));
    MHF_CHECK(net.ptp_connect(stream) == sockerr::kWouldBlock);
    const int remote = login(server, 2);
    const char ack[10]{};
    MHF_CHECK(send(remote, ack, sizeof(ack), 0) == 10);
    MHF_CHECK(eventually([&] { return net.ptp_connect(stream) == 0; }));

    // Fill the kernel send buffer. A synchronous retry loop would hang here.
    std::array<std::uint8_t, 51200> block{};
    unsigned count = 0;
    // A window update can briefly free room even before the peer reads.
    const auto limit = Clock::now() + 4s;
    while (count < 1024 && Clock::now() < limit) {
        block.fill(static_cast<std::uint8_t>(count));
        std::uint32_t n = block.size();
        const auto status = net.ptp_send(stream, block.data(), n);
        if (status == sockerr::kWouldBlock) {
            if (net.diagnostics().find("Stalls 1") != std::string::npos) break;
            std::this_thread::sleep_for(2ms);
            continue;
        }
        ++count;
        MHF_CHECK(status == 0 && n == block.size());
    }
    MHF_CHECK(count > 0 && count < 1024);
    MHF_CHECK(net.ptp_flush(stream) == sockerr::kWouldBlock);
    MHF_CHECK(net.ptp_stats().front().send_pending > 0);
    MHF_CHECK(net.diagnostics().find("Stalls 1") != std::string::npos);

    // A separate datagram socket must still deliver a complete frame.
    const int pdp = static_cast<int>(net.pdp_create(3000));
    const int datagram = login(server, 0);
    const std::uint8_t msg[]{11, 12, 13};
    MHF_CHECK(eventually([&] { return net.pdp_send(pdp, peer, 2000, msg, sizeof(msg)) == 0; }));
    std::array<std::uint8_t, 17> wire{};
    MHF_CHECK(recv(datagram, wire.data(), wire.size(), MSG_WAITALL) == 17);
    MHF_CHECK(std::equal(peer.begin(), peer.end(), wire.begin()));
    MHF_CHECK(wire[8] == 0xe0 && wire[9] == 0x2e && wire[10] == 3); // 12000 with port offset
    MHF_CHECK(std::memcmp(wire.data() + 14, msg, 3) == 0);
    close(datagram);
    MHF_CHECK(net.pdp_delete(pdp) == 0);

    for (unsigned i = 0; i < count; ++i) {
        std::uint32_t n = 0;
        MHF_CHECK(recv(remote, &n, sizeof(n), MSG_WAITALL) == 4 && n == block.size());
        MHF_CHECK(recv(remote, block.data(), block.size(), MSG_WAITALL) == 51200);
        MHF_CHECK(std::all_of(block.begin(), block.end(), [i](auto b) { return b == static_cast<std::uint8_t>(i); }));
    }
    MHF_CHECK(eventually([&] { return net.ptp_flush(stream) == 0; }));
    MHF_CHECK(net.ptp_stats().front().send_pending == 0);
    // A FIN arriving with the final frame must not hide that payload.
    const std::uint8_t final_frame[]{3, 0, 0, 0, 11, 12, 13};
    MHF_CHECK(send(remote, final_frame, sizeof(final_frame), 0) == 7);
    MHF_CHECK(shutdown(remote, SHUT_WR) == 0);
    std::uint32_t received = 0;
    MHF_CHECK(eventually([&] {
        received = block.size();
        return net.ptp_recv(stream, block.data(), received) == 0;
    }));
    MHF_CHECK(received == 3 && std::memcmp(block.data(), msg, 3) == 0);
    MHF_CHECK(eventually([&] { return net.ptp_recv(stream, block.data(), received) == sockerr::kDisconnected; }));
    MHF_CHECK(net.ptp_close(stream) == 0);
    close(remote);

    // Loss of the host listener must trigger a new login on the same guest id.
    const int listener = static_cast<int>(net.ptp_listen(4000));
    close(login(server, 1));
    Mac from{};
    std::uint16_t port = 0;
    MHF_CHECK(eventually([&] {
        MHF_CHECK(net.ptp_accept(listener, from, port) == as_status(sockerr::kWouldBlock));
        pollfd p{server, POLLIN, 0};
        return poll(&p, 1, 0) > 0;
    }));
    close(login(server, 1));
    MHF_CHECK(net.ptp_close(listener) == 0);

    // Pairing receives only a partial ACK. Closing must interrupt that wait.
    const int waiting = static_cast<int>(net.ptp_open(5000, peer, 6000));
    MHF_CHECK(net.ptp_connect(waiting) == sockerr::kWouldBlock);
    const int silent = login(server, 2);
    MHF_CHECK(send(silent, ack, 1, 0) == 1);
    std::this_thread::sleep_for(20ms);
    const auto start = Clock::now();
    MHF_CHECK(net.ptp_close(waiting) == 0);
    MHF_CHECK(Clock::now() - start < 1s);
    close(silent);
    close(server);
    return mhf::test::finish("adhoc relay");
}
