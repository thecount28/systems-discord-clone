/*
 * Systems-Level Discord Clone: UDP Multi-Channel Relay
 * ----------------------------------------------------
 * C++17 Linux server using POSIX UDP sockets, epoll, pthread CPU affinity,
 * cache-line alignment, channel routing, and jitter buffering.
 *
 * Packet format, all multi-byte fields in network byte order:
 *   uint8_t  packet_type    1 = audio, 2 = text, 3 = join, 4 = leave
 *   uint16_t channel_id
 *   uint32_t user_id
 *   uint32_t seq_num
 *   uint64_t timestamp_us
 *   payload bytes follow until end of datagram
 *
 * Native desktop clients send this UDP format directly.
 * Mobile browsers use web_gateway.py, which translates WSS frames into UDP.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

constexpr int DEFAULT_PORT = 7777;
constexpr int MAX_EVENTS = 64;
constexpr size_t MAX_DATAGRAM = 1500;
constexpr size_t ROUTE_QUEUE_LIMIT = 16384;
constexpr uint8_t PKT_AUDIO = 1;
constexpr uint8_t PKT_TEXT = 2;
constexpr uint8_t PKT_JOIN = 3;
constexpr uint8_t PKT_LEAVE = 4;

std::atomic<bool> g_running{true};

uint64_t htonll(uint64_t value) {
    static const int one = 1;
    if (*reinterpret_cast<const char*>(&one) == 0) return value;
    return (static_cast<uint64_t>(htonl(value & 0xffffffffULL)) << 32) | htonl(value >> 32);
}

uint64_t ntohll(uint64_t value) {
    return htonll(value);
}

struct PacketHeader {
    uint8_t type;
    uint16_t channel_id;
    uint32_t user_id;
    uint32_t seq_num;
    uint64_t timestamp_us;
};

constexpr size_t HEADER_SIZE = 1 + 2 + 4 + 4 + 8;

struct Endpoint {
    sockaddr_in addr{};

    bool operator==(const Endpoint& other) const {
        return addr.sin_addr.s_addr == other.addr.sin_addr.s_addr && addr.sin_port == other.addr.sin_port;
    }
};

struct EndpointHash {
    size_t operator()(const Endpoint& ep) const {
        return std::hash<uint64_t>{}((static_cast<uint64_t>(ep.addr.sin_addr.s_addr) << 32) | ep.addr.sin_port);
    }
};

struct RoutedPacket {
    PacketHeader header{};
    Endpoint source{};
    std::vector<uint8_t> payload;
    std::vector<uint8_t> wire;
};

/*
 * alignas(64) places frequently touched synchronization objects on their own
 * cache lines. On multicore CPUs this reduces false sharing: core 0 can push
 * packets while core 1 pops/routs without bouncing unrelated fields around.
 */
struct alignas(64) RouteQueue {
    std::mutex mutex;
    pthread_cond_t not_empty = PTHREAD_COND_INITIALIZER;
    pthread_cond_t not_full = PTHREAD_COND_INITIALIZER;
    std::deque<RoutedPacket> queue;

    bool push(RoutedPacket packet) {
        std::unique_lock<std::mutex> lock(mutex);
        while (queue.size() >= ROUTE_QUEUE_LIMIT && g_running.load()) {
            pthread_cond_wait(&not_full, mutex.native_handle());
        }
        if (!g_running.load()) return false;
        queue.push_back(std::move(packet));
        pthread_cond_signal(&not_empty);
        return true;
    }

    bool pop(RoutedPacket& packet) {
        std::unique_lock<std::mutex> lock(mutex);
        while (queue.empty() && g_running.load()) {
            pthread_cond_wait(&not_empty, mutex.native_handle());
        }
        if (queue.empty()) return false;
        packet = std::move(queue.front());
        queue.pop_front();
        pthread_cond_signal(&not_full);
        return true;
    }

    void stop() {
        pthread_cond_broadcast(&not_empty);
        pthread_cond_broadcast(&not_full);
    }
};

struct JitterKey {
    uint16_t channel_id;
    uint32_t user_id;

    bool operator==(const JitterKey& other) const {
        return channel_id == other.channel_id && user_id == other.user_id;
    }
};

struct JitterKeyHash {
    size_t operator()(const JitterKey& key) const {
        return std::hash<uint64_t>{}((static_cast<uint64_t>(key.channel_id) << 32) | key.user_id);
    }
};

class JitterBuffer {
public:
    std::vector<RoutedPacket> insert(RoutedPacket packet) {
        if (packet.header.type != PKT_AUDIO) return {std::move(packet)};

        std::vector<RoutedPacket> ready;
        if (!expected_) expected_ = packet.header.seq_num;

        pending_[packet.header.seq_num] = std::move(packet);
        flush_in_order(ready);

        /*
         * If packets arrive badly scrambled, do not let memory grow forever.
         * After a small depth, release the lowest sequence we have and move on.
         */
        while (pending_.size() > 32) {
            auto it = pending_.begin();
            expected_ = it->first + 1;
            ready.push_back(std::move(it->second));
            pending_.erase(it);
            flush_in_order(ready);
        }
        return ready;
    }

private:
    std::optional<uint32_t> expected_;
    std::map<uint32_t, RoutedPacket> pending_;

    void flush_in_order(std::vector<RoutedPacket>& ready) {
        while (expected_) {
            auto it = pending_.find(*expected_);
            if (it == pending_.end()) break;
            ready.push_back(std::move(it->second));
            pending_.erase(it);
            *expected_ += 1;
        }
    }
};

class UdpDiscordServer {
public:
    explicit UdpDiscordServer(int port) : port_(port) {}

    ~UdpDiscordServer() {
        stop();
        if (udp_fd_ >= 0) close(udp_fd_);
        if (epoll_fd_ >= 0) close(epoll_fd_);
        if (dev_fd_ >= 0) close(dev_fd_);
    }

    void run() {
        signal(SIGPIPE, SIG_IGN);
        setup_udp_socket();
        open_kernel_ring();

        router_started_ = true;
        pthread_create(&router_thread_, nullptr, &UdpDiscordServer::router_entry, this);
        pin_current_thread(0, "epoll/network");

        std::cout << "UDP Discord relay listening on 0.0.0.0:" << port_ << "\n";
        std::cout << "Kernel DSP ring: " << (dev_fd_ >= 0 ? "enabled /dev/voip_ring" : "not loaded, passthrough") << "\n";

        std::vector<epoll_event> events(MAX_EVENTS);
        while (g_running.load()) {
            int n = epoll_wait(epoll_fd_, events.data(), static_cast<int>(events.size()), 1000);
            if (n < 0) {
                if (errno == EINTR) continue;
                throw std::runtime_error(std::string("epoll_wait failed: ") + strerror(errno));
            }
            for (int i = 0; i < n; ++i) {
                if (events[i].data.fd == udp_fd_ && (events[i].events & EPOLLIN)) {
                    drain_udp_socket();
                }
            }
        }
    }

    void stop() {
        g_running.store(false);
        route_queue_.stop();
        if (router_started_) pthread_join(router_thread_, nullptr);
        router_started_ = false;
    }

private:
    int port_;
    int udp_fd_ = -1;
    int epoll_fd_ = -1;
    int dev_fd_ = -1;
    pthread_t router_thread_{};
    bool router_started_ = false;
    RouteQueue route_queue_;

    alignas(64) std::mutex channels_mutex_;
    std::unordered_map<uint16_t, std::unordered_map<uint32_t, Endpoint>> channels_;
    std::unordered_map<JitterKey, JitterBuffer, JitterKeyHash> jitter_;

    static void pin_current_thread(int cpu, const char* name) {
        cpu_set_t cpuset;
        CPU_ZERO(&cpuset);
        CPU_SET(cpu, &cpuset);
        int rc = pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
        if (rc != 0) {
            std::cerr << "CPU affinity warning for " << name << ": " << strerror(rc) << "\n";
        } else {
            std::cout << "Pinned " << name << " thread to CPU core " << cpu << "\n";
        }
    }

    static int set_nonblocking(int fd) {
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0) return -1;
        return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }

    void setup_udp_socket() {
        udp_fd_ = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (udp_fd_ < 0) throw std::runtime_error("socket(AF_INET, SOCK_DGRAM) failed");

        int yes = 1;
        setsockopt(udp_fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(static_cast<uint16_t>(port_));
        if (bind(udp_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
            throw std::runtime_error(std::string("bind UDP failed: ") + strerror(errno));
        }

        epoll_fd_ = epoll_create1(EPOLL_CLOEXEC);
        if (epoll_fd_ < 0) throw std::runtime_error("epoll_create1 failed");

        epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.fd = udp_fd_;
        if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, udp_fd_, &ev) < 0) {
            throw std::runtime_error("epoll_ctl UDP add failed");
        }
    }

    void open_kernel_ring() {
        dev_fd_ = open("/dev/voip_ring", O_RDWR | O_NONBLOCK);
        if (dev_fd_ < 0) {
            std::cerr << "Could not open /dev/voip_ring: " << strerror(errno) << "\n";
        }
    }

    static bool parse_datagram(const uint8_t* data, size_t len, PacketHeader& header, std::vector<uint8_t>& payload) {
        if (len < HEADER_SIZE) return false;
        size_t off = 0;

        header.type = data[off++];

        uint16_t channel_n;
        std::memcpy(&channel_n, data + off, sizeof(channel_n));
        off += sizeof(channel_n);
        header.channel_id = ntohs(channel_n);

        uint32_t user_n;
        std::memcpy(&user_n, data + off, sizeof(user_n));
        off += sizeof(user_n);
        header.user_id = ntohl(user_n);

        uint32_t seq_n;
        std::memcpy(&seq_n, data + off, sizeof(seq_n));
        off += sizeof(seq_n);
        header.seq_num = ntohl(seq_n);

        uint64_t ts_n;
        std::memcpy(&ts_n, data + off, sizeof(ts_n));
        off += sizeof(ts_n);
        header.timestamp_us = ntohll(ts_n);

        payload.assign(data + off, data + len);
        return true;
    }

    static std::vector<uint8_t> serialize(const PacketHeader& header, const std::vector<uint8_t>& payload) {
        std::vector<uint8_t> out;
        out.resize(HEADER_SIZE + payload.size());
        size_t off = 0;
        out[off++] = header.type;

        uint16_t channel_n = htons(header.channel_id);
        std::memcpy(out.data() + off, &channel_n, sizeof(channel_n));
        off += sizeof(channel_n);

        uint32_t user_n = htonl(header.user_id);
        std::memcpy(out.data() + off, &user_n, sizeof(user_n));
        off += sizeof(user_n);

        uint32_t seq_n = htonl(header.seq_num);
        std::memcpy(out.data() + off, &seq_n, sizeof(seq_n));
        off += sizeof(seq_n);

        uint64_t ts_n = htonll(header.timestamp_us);
        std::memcpy(out.data() + off, &ts_n, sizeof(ts_n));
        off += sizeof(ts_n);

        std::memcpy(out.data() + off, payload.data(), payload.size());
        return out;
    }

    void drain_udp_socket() {
        while (true) {
            uint8_t buffer[MAX_DATAGRAM];
            Endpoint source;
            socklen_t slen = sizeof(source.addr);
            ssize_t n = recvfrom(udp_fd_, buffer, sizeof(buffer), 0, reinterpret_cast<sockaddr*>(&source.addr), &slen);
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) return;
                std::cerr << "recvfrom failed: " << strerror(errno) << "\n";
                return;
            }

            PacketHeader header{};
            std::vector<uint8_t> payload;
            if (!parse_datagram(buffer, static_cast<size_t>(n), header, payload)) continue;

            register_user(header.channel_id, header.user_id, source);

            if (header.type == PKT_LEAVE) {
                unregister_user(header.channel_id, header.user_id);
                continue;
            }

            if (header.type == PKT_JOIN) {
                std::cout << "join user=" << header.user_id << " channel=" << header.channel_id << "\n";
                continue;
            }

            if (header.type == PKT_AUDIO) payload = dsp_roundtrip(payload);
            route_queue_.push(RoutedPacket{header, source, payload, serialize(header, payload)});
        }
    }

    std::vector<uint8_t> dsp_roundtrip(const std::vector<uint8_t>& payload) {
        if (dev_fd_ < 0 || payload.empty()) return payload;

        ssize_t written = write(dev_fd_, payload.data(), payload.size());
        if (written <= 0) return payload;

        std::vector<uint8_t> out(static_cast<size_t>(written));
        ssize_t read_n = read(dev_fd_, out.data(), out.size());
        if (read_n <= 0) return payload;
        out.resize(static_cast<size_t>(read_n));
        return out;
    }

    void register_user(uint16_t channel_id, uint32_t user_id, const Endpoint& ep) {
        std::lock_guard<std::mutex> lock(channels_mutex_);
        channels_[channel_id][user_id] = ep;
    }

    void unregister_user(uint16_t channel_id, uint32_t user_id) {
        std::lock_guard<std::mutex> lock(channels_mutex_);
        auto it = channels_.find(channel_id);
        if (it == channels_.end()) return;
        it->second.erase(user_id);
        if (it->second.empty()) channels_.erase(it);
    }

    static void* router_entry(void* arg) {
        auto* self = static_cast<UdpDiscordServer*>(arg);
        pin_current_thread(1, "audio-routing");

        RoutedPacket packet;
        while (g_running.load() && self->route_queue_.pop(packet)) {
            JitterKey key{packet.header.channel_id, packet.header.user_id};
            auto ready = self->jitter_[key].insert(std::move(packet));
            for (const auto& pkt : ready) self->broadcast(pkt);
        }
        return nullptr;
    }

    void broadcast(const RoutedPacket& packet) {
        std::vector<Endpoint> recipients;
        std::unordered_set<Endpoint, EndpointHash> seen;
        {
            std::lock_guard<std::mutex> lock(channels_mutex_);
            auto channel = channels_.find(packet.header.channel_id);
            if (channel == channels_.end()) return;
            for (const auto& [user, ep] : channel->second) {
                if (user != packet.header.user_id && seen.insert(ep).second) recipients.push_back(ep);
            }
        }

        for (const Endpoint& ep : recipients) {
            sendto(udp_fd_, packet.wire.data(), packet.wire.size(), 0,
                   reinterpret_cast<const sockaddr*>(&ep.addr), sizeof(ep.addr));
        }
    }
};

void on_signal(int) {
    g_running.store(false);
}

} // namespace

int main(int argc, char** argv) {
    int port = argc > 1 ? std::stoi(argv[1]) : DEFAULT_PORT;

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    try {
        UdpDiscordServer server(port);
        server.run();
    } catch (const std::exception& ex) {
        std::cerr << "Fatal: " << ex.what() << "\n";
        return 1;
    }
    return 0;
}
