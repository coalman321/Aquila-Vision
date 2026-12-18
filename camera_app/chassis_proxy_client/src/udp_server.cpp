#include "chassis_proxy_client/udp_server.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstring>
#include <system_error>

namespace proxy_client {

namespace {
// Largest datagram we accept; envelopes are far smaller than one Ethernet frame
constexpr size_t kMaxPacketSize = 1500;

// Linux gives nanosecond receive stamps; other platforms (macOS builds) only microsecond ones
#ifdef SO_TIMESTAMPNS
constexpr int RX_TIMESTAMP_OPTION = SO_TIMESTAMPNS;
constexpr int RX_TIMESTAMP_CMSG = SCM_TIMESTAMPNS;
using rx_timestamp_t = struct timespec;
std::chrono::system_clock::duration sinceEpoch(const struct timespec &ts) {
    return std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds(ts.tv_sec) +
                                                                          std::chrono::nanoseconds(ts.tv_nsec));
}
#else
constexpr int RX_TIMESTAMP_OPTION = SO_TIMESTAMP;
constexpr int RX_TIMESTAMP_CMSG = SCM_TIMESTAMP;
using rx_timestamp_t = struct timeval;
std::chrono::system_clock::duration sinceEpoch(const struct timeval &tv) {
    return std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::seconds(tv.tv_sec) +
                                                                          std::chrono::microseconds(tv.tv_usec));
}
#endif
}  // namespace

UdpServer::UdpServer(int local_port, const std::string &remote_addr, int remote_port) :
    remote_addr_(remote_addr), remote_port_(remote_port), local_port_(local_port) {
    // open the socket
    socket_fd_ = socket(AF_INET, SOCK_DGRAM, 0);
    if (socket_fd_ < 0) {
        throw std::system_error(errno, std::system_category(), "Failed to open socket for communication");
    }

    // Translate the local hostname to an address
    memset(&local_addr_cfg_, 0, sizeof(local_addr_cfg_));
    local_addr_cfg_.sin_addr.s_addr = INADDR_ANY;
    local_addr_cfg_.sin_port = htons(local_port);
    local_addr_cfg_.sin_family = AF_INET;

    // Translate the remote hostname to an address
    memset(&remote_addr_cfg_, 0, sizeof(remote_addr_cfg_));
    remote_addr_cfg_.sin_addr.s_addr = inet_addr(remote_addr_.c_str());
    remote_addr_cfg_.sin_port = htons(remote_port_);
    remote_addr_cfg_.sin_family = AF_INET;

    // bind the local port
    if (bind(socket_fd_, (const struct sockaddr *)&local_addr_cfg_, sizeof(local_addr_cfg_)) < 0) {
        const int bind_errno = errno;
        close(socket_fd_);
        throw std::system_error(bind_errno, std::system_category(), "Failed to bind local socket for communication");
    }

    // make socket non blocking if blocking
    int socket_flags = fcntl(socket_fd_, F_GETFL);
    if (!(socket_flags & O_NONBLOCK)) {
        if (fcntl(socket_fd_, F_SETFL, socket_flags | O_NONBLOCK) < 0) {
            const int fcntl_errno = errno;
            close(socket_fd_);
            throw std::system_error(fcntl_errno, std::system_category(), "unable to set nonblocking socket");
        }
    }

    // Ask the kernel to stamp each datagram on arrival, so receive times don't include the wait until the
    // next processPackets() call. Not fatal: without it lastReceiveTime() falls back to the read time.
    const int enable = 1;
    setsockopt(socket_fd_, SOL_SOCKET, RX_TIMESTAMP_OPTION, &enable, sizeof(enable));
}

UdpServer::~UdpServer() {
    if (socket_fd_ >= 0) {
        close(socket_fd_);
    }
}

UdpServer::ReceiveResult UdpServer::processPackets() {
    std::array<char, kMaxPacketSize> data;

    struct sockaddr_in cliaddr;
    memset(&cliaddr, 0, sizeof(cliaddr));

    struct iovec iov;
    iov.iov_base = data.data();
    iov.iov_len = data.size();

    alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(rx_timestamp_t))];
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_name = &cliaddr;
    msg.msg_namelen = sizeof(cliaddr);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);

    ssize_t received = recvmsg(socket_fd_, &msg, 0);

    if (received < 0 && (errno == EWOULDBLOCK || errno == EAGAIN)) {
        return ReceiveResult::NO_PACKET;
    } else if (received < 0) {
        throw std::system_error(errno, std::system_category(), "socket read failed");
    }

    last_receive_time_ = std::chrono::system_clock::now();
    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == RX_TIMESTAMP_CMSG) {
            rx_timestamp_t stamp;
            memcpy(&stamp, CMSG_DATA(cmsg), sizeof(stamp));
            last_receive_time_ = std::chrono::system_clock::time_point(sinceEpoch(stamp));
            break;
        }
    }

    v1::Envelope envelope;
    if (!envelope.ParseFromArray(data.data(), static_cast<int>(received))) {
        return ReceiveResult::MALFORMED;
    }

    if (envelope.protocol_version() != v1::PROTOCOL_VERSION_CURRENT) {
        return ReceiveResult::VERSION_MISMATCH;
    }

    // fire the correct callback
    auto it = handlers_.find(envelope.payload_case());
    if (it == handlers_.end()) {
        return ReceiveResult::UNHANDLED;
    }
    it->second(envelope);

    return ReceiveResult::DISPATCHED;
}

void UdpServer::registerHandler(v1::Envelope::PayloadCase payload, handler_t handler) {
    handlers_[payload] = std::move(handler);
}

void UdpServer::send(v1::Envelope envelope) {
    envelope.set_protocol_version(v1::PROTOCOL_VERSION_CURRENT);
    const std::string byte_buffer = envelope.SerializeAsString();

    int err = sendto(socket_fd_, byte_buffer.data(), byte_buffer.size(), 0, (struct sockaddr *)&remote_addr_cfg_,
                     sizeof(remote_addr_cfg_));
    if (err < 0) {
        throw std::system_error(errno, std::system_category(), "Failed to send message to server");
    }
}

}  // namespace proxy_client
