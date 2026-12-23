#include "quic.hpp"
#include <juice/juice.h>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <sodium.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#endif
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace crane {
std::string (*routeForTest)(std::string) = nullptr;
namespace {
using Clock = std::chrono::steady_clock;
constexpr unsigned char Protocol[] = "\x0b" "crane-files";     // length first, as TLS wants it
constexpr size_t MaxPacket = 1452;
constexpr uint64_t Window = 96u << 20;                         // more than Bulk ever has on its way
constexpr size_t MaxInbox = 192u << 20;
ngtcp2_tstamp stamp() { return (ngtcp2_tstamp)std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count(); }
void need(bool ok, const char* what) { if (!ok) throw std::runtime_error(what); }
template<auto F> struct Free { template<class T> void operator()(T* p) const { F(p); } };
using Key = std::unique_ptr<EVP_PKEY, Free<EVP_PKEY_free>>;
using Certificate = std::unique_ptr<X509, Free<X509_free>>;

std::string fingerprint(X509* c) {
    unsigned char d[EVP_MAX_MD_SIZE]; unsigned n = 0;
    need(c && X509_digest(c, EVP_sha256(), d, &n) == 1 && n == 32, "Cannot read the certificate");
    char hex[65]; sodium_bin2hex(hex, sizeof hex, d, n);
    return hex;
}
}

struct Quic::Impl {
    // Shared between the caller, libjuice's thread and ours
    mutable std::mutex m;
    std::condition_variable wake;
    std::deque<std::string> datagrams;
    std::deque<Frame> outbox;
    std::deque<std::string> inbox;
    size_t outboxBytes = 0, inboxBytes = 0, holding = 0;       // holding: taken from the outbox, not sent yet
    Description here, there;
    bool gathered = false, iceUp = false, open = false, over = false, stop = false;
    std::string reason;
    Stats figures;

    juice_agent_t* agent = nullptr;
    bool client;
    Clock::time_point began = Clock::now();

    // Only touched by our thread once it runs
    Key key; Certificate cert;
    SSL_CTX* tls = nullptr; SSL* ssl = nullptr;
    ngtcp2_crypto_ossl_ctx* session = nullptr;
    ngtcp2_conn* conn = nullptr;
    ngtcp2_crypto_conn_ref ref{};
    sockaddr_in a{}, b{};                                      // libjuice picks the real addresses. These only satisfy the interface
    ngtcp2_path path{};
    int64_t stream = -1;
    struct Piece { char head[4]; Frame frame; uint64_t start; size_t size() const { return 4 + frame->size(); } };
    std::deque<Piece> kept;                                    // everything the other side hasn't confirmed
    uint64_t written = 0, end = 0;                             // stream positions: handed to QUIC, and queued
    size_t cursor = 0;                                         // the piece `written` is in
    std::string partial;                                       // the frame being received
    std::thread thread;

    // Handing packets to the system is about half the work at high speed, so it has a thread of its own.
    std::mutex sm;
    std::condition_variable sendWake;
    std::vector<std::string> sending;                          // built, waiting for the sender
    size_t backlog = 0;                                        // these and the ones the sender is on
    bool sendStop = false;
    std::thread sender;

    explicit Impl(bool c) : client(c) {}

    // ---- libjuice ----
    static void onState(juice_agent_t*, juice_state_t s, void* u) {
        auto& q = *static_cast<Impl*>(u); std::lock_guard l(q.m);
        if (s == JUICE_STATE_CONNECTED || s == JUICE_STATE_COMPLETED) q.iceUp = true;
        if (s == JUICE_STATE_FAILED) q.end_("No direct path for the fast connection");
        q.wake.notify_one();
    }
    static void onGathered(juice_agent_t* agent, void* u) {
        auto& q = *static_cast<Impl*>(u);
        char sdp[JUICE_MAX_SDP_STRING_LEN]{};
        int ok = juice_get_local_description(agent, sdp, sizeof sdp);
        std::lock_guard l(q.m);
        if (ok < 0) q.end_("Cannot describe the fast connection"); else { q.here.sdp = sdp; q.gathered = true; }
    }
    static void onPacket(juice_agent_t*, const char* data, size_t n, void* u) {
        auto& q = *static_cast<Impl*>(u);
        bool first;
        { std::lock_guard l(q.m); if (q.over || q.datagrams.size() > 65536) return; first = q.datagrams.empty(); q.datagrams.emplace_back(data, n); }
        if (first) q.wake.notify_one();
    }
    void end_(const std::string& why) { if (!over) { over = true; open = false; reason = why; } wake.notify_one(); }   // m is held

    void prepare(const std::string& ice) {
        static const bool once = ngtcp2_crypto_ossl_init() == 0;
        need(once, "Cannot start encryption for the fast connection");
        key.reset(EVP_EC_gen("P-256")); cert.reset(X509_new());
        need(key && cert, "Cannot make a certificate");
        unsigned char serial[8]; randombytes_buf(serial, sizeof serial); serial[0] &= 0x7f;
        auto* number = BN_bin2bn(serial, sizeof serial, nullptr);
        BN_to_ASN1_INTEGER(number, X509_get_serialNumber(cert.get())); BN_free(number);
        X509_set_version(cert.get(), 2);
        X509_gmtime_adj(X509_getm_notBefore(cert.get()), -86400); X509_gmtime_adj(X509_getm_notAfter(cert.get()), 7 * 86400);
        X509_set_pubkey(cert.get(), key.get());
        auto* name = X509_get_subject_name(cert.get());
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char*)"crane", -1, -1, 0);
        X509_set_issuer_name(cert.get(), name);
        need(X509_sign(cert.get(), key.get(), EVP_sha256()) > 0, "Cannot sign a certificate");
        here.certificate = fingerprint(cert.get());

        juice_set_log_level(JUICE_LOG_LEVEL_NONE);
        juice_config_t c{};
        c.concurrency_mode = JUICE_CONCURRENCY_MODE_THREAD;
        c.cb_state_changed = onState; c.cb_gathering_done = onGathered; c.cb_recv = onPacket; c.user_ptr = this;
        if (auto* e = std::getenv("CRANE_LOOPBACK_ONLY"); e && *e && std::string(e) != "0") c.bind_address = "127.0.0.1";
        // stun:host:port or turn:user:password@host:port
        std::string host, user, password; uint16_t port = 3478;
        juice_turn_server_t relay{};
        if (auto colon = ice.find(':'); colon != ice.npos) {
            auto kind = ice.substr(0, colon), rest = ice.substr(colon + 1);
            rest = rest.substr(0, rest.find('?'));
            if (auto at = rest.rfind('@'); at != rest.npos) {
                auto who = rest.substr(0, at); rest = rest.substr(at + 1);
                auto split = who.find(':'); user = who.substr(0, split); if (split != who.npos) password = who.substr(split + 1);
            }
            if (auto p = rest.rfind(':'); p != rest.npos && rest.find(']', p) == rest.npos) { port = (uint16_t)std::atoi(rest.c_str() + p + 1); rest.resize(p); }
            host = rest;
            if (!host.empty() && kind == "stun") { c.stun_server_host = host.c_str(); c.stun_server_port = port; }
            if (!host.empty() && kind == "turn" && ice.find("transport=tcp") == ice.npos) {
                relay = {host.c_str(), user.c_str(), password.c_str(), port}; c.turn_servers = &relay; c.turn_servers_count = 1;
            }
        }
        agent = juice_create(&c);
        need(agent, "Cannot open the fast connection");
    }
    void remote(const Description& d) {
        need(d.certificate.size() == 64 && d.sdp.size() < JUICE_MAX_SDP_STRING_LEN, "Invalid fast connection details");
        { std::lock_guard l(m); if (!there.sdp.empty()) return; there = d; }
        auto sdp = routeForTest ? routeForTest(d.sdp) : d.sdp;
        need(juice_set_remote_description(agent, sdp.c_str()) >= 0, "Invalid fast connection details");
        juice_set_remote_gathering_done(agent);
    }

    // ---- TLS and QUIC, on our thread ----
    static ngtcp2_conn* connOf(ngtcp2_crypto_conn_ref* r) { return static_cast<Impl*>(r->user_data)->conn; }
    // The certificate only has to be the one announced over the tunnel.
    static int verify(X509_STORE_CTX* c, void* u) {
        auto& q = *static_cast<Impl*>(u);
        try { std::lock_guard l(q.m); return fingerprint(X509_STORE_CTX_get0_cert(c)) == q.there.certificate; } catch (const std::exception&) { return 0; }
    }
    static int choose(SSL*, const unsigned char** out, unsigned char* n, const unsigned char* in, unsigned inLen, void*) {
        unsigned char* pick = nullptr;
        if (SSL_select_next_proto(&pick, n, Protocol, sizeof Protocol - 1, in, inLen) != OPENSSL_NPN_NEGOTIATED) return SSL_TLSEXT_ERR_ALERT_FATAL;
        *out = pick; return SSL_TLSEXT_ERR_OK;
    }
    void secure() {
        tls = SSL_CTX_new(client ? TLS_client_method() : TLS_server_method());
        need(tls && SSL_CTX_set_min_proto_version(tls, TLS1_3_VERSION) && SSL_CTX_use_certificate(tls, cert.get()) == 1 &&
             SSL_CTX_use_PrivateKey(tls, key.get()) == 1, "Cannot secure the fast connection");
        SSL_CTX_set_verify(tls, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
        SSL_CTX_set_cert_verify_callback(tls, verify, this);
        SSL_CTX_set_session_cache_mode(tls, SSL_SESS_CACHE_OFF);
        if (!client) { SSL_CTX_set_alpn_select_cb(tls, choose, nullptr); SSL_CTX_set_num_tickets(tls, 0); }
        ssl = SSL_new(tls);
        need(ssl, "Cannot secure the fast connection");
        ref.get_conn = connOf; ref.user_data = this;
        SSL_set_app_data(ssl, &ref);
        need(ngtcp2_crypto_ossl_ctx_new(&session, ssl) == 0, "Cannot secure the fast connection");
        need((client ? ngtcp2_crypto_ossl_configure_client_session(ssl) : ngtcp2_crypto_ossl_configure_server_session(ssl)) == 0, "Cannot secure the fast connection");
        if (client) { SSL_set_connect_state(ssl); SSL_set_alpn_protos(ssl, Protocol, sizeof Protocol - 1); } else SSL_set_accept_state(ssl);
    }
    static void random(uint8_t* to, size_t n, const ngtcp2_rand_ctx*) { randombytes_buf(to, n); }
    static int newId(ngtcp2_conn*, ngtcp2_cid* id, uint8_t* token, size_t n, void*) {
        randombytes_buf(id->data, n); id->datalen = n; randombytes_buf(token, NGTCP2_STATELESS_RESET_TOKENLEN); return 0;
    }
    static int onDone(ngtcp2_conn* c, void* u) {
        auto& q = *static_cast<Impl*>(u);
        if (!q.client) return 0;
        // The other side learns of the stream from its first bytes, so an empty frame opens it.
        if (ngtcp2_conn_open_bidi_stream(c, &q.stream, nullptr) != 0) return NGTCP2_ERR_CALLBACK_FAILURE;
        q.queue(std::make_shared<const std::string>());
        std::lock_guard l(q.m); q.open = true;
        return 0;
    }
    static int onData(ngtcp2_conn* c, uint32_t, int64_t id, uint64_t, const uint8_t* data, size_t n, void* u, void*) {
        auto& q = *static_cast<Impl*>(u);
        if (!q.client && q.stream < 0) { q.stream = id; std::lock_guard l(q.m); q.open = true; }
        if (id != q.stream) return NGTCP2_ERR_CALLBACK_FAILURE;
        ngtcp2_conn_extend_max_stream_offset(c, id, n); ngtcp2_conn_extend_max_offset(c, n);
        while (n) {
            size_t want = 4;
            if (q.partial.size() >= 4) {
                uint32_t size; std::memcpy(&size, q.partial.data(), 4);
                if (size > MaxFrame) return NGTCP2_ERR_CALLBACK_FAILURE;
                want += size;
            }
            auto part = std::min(n, want - q.partial.size());
            q.partial.append((const char*)data, part); data += part; n -= part;
            if (q.partial.size() == 4) {
                uint32_t size; std::memcpy(&size, q.partial.data(), 4);
                if (size > MaxFrame) return NGTCP2_ERR_CALLBACK_FAILURE;
                if (!size) { q.partial.clear(); continue; }
                q.partial.reserve(4 + size);
            } else if (q.partial.size() == want && want > 4) {
                std::string frame = q.partial.substr(4);
                q.partial.clear();
                std::lock_guard l(q.m);
                q.inboxBytes += frame.size(); q.inbox.push_back(std::move(frame));
                if (q.inboxBytes > MaxInbox) return NGTCP2_ERR_CALLBACK_FAILURE;
            }
        }
        return 0;
    }
    static int onConfirmed(ngtcp2_conn*, int64_t, uint64_t offset, uint64_t n, void* u, void*) {
        auto& q = *static_cast<Impl*>(u);
        while (!q.kept.empty() && q.cursor && q.kept.front().start + q.kept.front().size() <= offset + n) { q.kept.pop_front(); --q.cursor; }
        return 0;
    }
    void queue(Frame f) {
        Piece p{{}, std::move(f), end};
        uint32_t n = (uint32_t)p.frame->size(); std::memcpy(p.head, &n, 4);
        end += p.size(); kept.push_back(std::move(p));
    }
    void begin(const ngtcp2_pkt_hd* first) {
        secure();
        ngtcp2_callbacks c{};
        c.client_initial = ngtcp2_crypto_client_initial_cb; c.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
        c.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb; c.encrypt = ngtcp2_crypto_encrypt_cb; c.decrypt = ngtcp2_crypto_decrypt_cb;
        c.hp_mask = ngtcp2_crypto_hp_mask_cb; c.recv_retry = ngtcp2_crypto_recv_retry_cb; c.update_key = ngtcp2_crypto_update_key_cb;
        c.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb; c.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
        c.get_path_challenge_data = ngtcp2_crypto_get_path_challenge_data_cb; c.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
        c.rand = random; c.get_new_connection_id = newId;
        c.handshake_completed = onDone; c.recv_stream_data = onData; c.acked_stream_data_offset = onConfirmed;
        ngtcp2_settings s; ngtcp2_settings_default(&s);
        s.initial_ts = stamp(); s.cc_algo = bbr ? NGTCP2_CC_ALGO_BBR : NGTCP2_CC_ALGO_CUBIC;
        s.max_tx_udp_payload_size = MaxPacket; s.handshake_timeout = 20 * NGTCP2_SECONDS;
        s.ack_thresh = 10;                                     // confirming every other packet costs a lot of work at high speed
        ngtcp2_transport_params t; ngtcp2_transport_params_default(&t);
        t.initial_max_streams_bidi = client ? 0 : 1; t.initial_max_data = Window;
        t.initial_max_stream_data_bidi_local = t.initial_max_stream_data_bidi_remote = Window;
        t.max_idle_timeout = 30 * NGTCP2_SECONDS; t.disable_active_migration = 1;
        ngtcp2_cid mine, theirs; mine.datalen = theirs.datalen = 16;
        randombytes_buf(mine.data, 16); randombytes_buf(theirs.data, 16);
        a.sin_family = b.sin_family = AF_INET; a.sin_addr.s_addr = b.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = htons(1); b.sin_port = htons(2);
        path.local = {(ngtcp2_sockaddr*)&a, sizeof a}; path.remote = {(ngtcp2_sockaddr*)&b, sizeof b};
        int rc;
        if (first) {
            t.original_dcid = first->dcid; t.original_dcid_present = 1;
            rc = ngtcp2_conn_server_new(&conn, &first->scid, &mine, &path, first->version, &c, &s, &t, nullptr, this);
        } else rc = ngtcp2_conn_client_new(&conn, &theirs, &mine, &path, NGTCP2_PROTO_VER_V1, &c, &s, &t, nullptr, this);
        need(rc == 0, "Cannot start the fast connection");
        ngtcp2_conn_set_tls_native_handle(conn, session);
        ngtcp2_conn_set_keep_alive_timeout(conn, 10 * NGTCP2_SECONDS);
    }
    void sendLoop() {
        std::vector<std::string> batch;
        for (;;) {
            {
                std::unique_lock l(sm);
                backlog -= batch.size(); batch.clear();
                sendWake.wait(l, [&] { return sendStop || !sending.empty(); });
                if (sending.empty()) return;                   // stopping, and everything is out
                batch.swap(sending);
            }
            // A full socket is worth waiting for. Any other trouble counts as a lost packet.
            for (auto& d : batch)
                for (int i = 0; i < 200 && juice_send(agent, d.data(), d.size()) == JUICE_ERR_AGAIN; ++i) std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    }
    void write() {
        { std::lock_guard l(sm); if (backlog > 256) return; }  // the socket is behind
        std::vector<std::string> batch;
        char packet[MaxPacket];
        size_t sent = 0, burst = std::max<size_t>(ngtcp2_conn_get_send_quantum2(conn), MaxPacket);
        bool blocked = false;
        while (sent < burst) {
            auto now = stamp();
            ngtcp2_vec parts[8]; size_t count = 0; ngtcp2_ssize taken = -1;
            if (stream >= 0 && !blocked && written < end) {
                for (size_t i = cursor; i < kept.size() && count + 2 <= 8 && count < 6; ++i) {
                    auto& k = kept[i]; size_t skip = i == cursor ? size_t(written - k.start) : 0;
                    if (skip < 4) parts[count++] = {(uint8_t*)k.head + skip, 4 - skip};
                    size_t body = skip > 4 ? skip - 4 : 0;
                    if (body < k.frame->size()) parts[count++] = {(uint8_t*)k.frame->data() + body, k.frame->size() - body};
                }
            }
            auto n = ngtcp2_conn_writev_stream(conn, nullptr, nullptr, (uint8_t*)packet, sizeof packet, &taken, NGTCP2_WRITE_STREAM_FLAG_NONE,
                                               count ? stream : -1, count ? parts : nullptr, count, now);
            if (n == NGTCP2_ERR_STREAM_DATA_BLOCKED) { blocked = true; continue; }
            if (n < 0) throw std::runtime_error(std::string("The fast connection stopped: ") + ngtcp2_strerror((int)n));
            if (n == 0) break;
            if (count && taken > 0) {
                written += (uint64_t)taken;
                while (cursor < kept.size() && kept[cursor].start + kept[cursor].size() <= written) ++cursor;
            }
            sent += (size_t)n;
            batch.emplace_back(packet, (size_t)n);
        }
        ngtcp2_conn_update_pkt_tx_time(conn, stamp());
        if (batch.empty()) return;
        { std::lock_guard l(sm); backlog += batch.size(); for (auto& d : batch) sending.push_back(std::move(d)); }
        sendWake.notify_one();
    }
    void run() {
        try {
            { std::unique_lock l(m); wake.wait(l, [&] { return stop || over || (iceUp && !there.sdp.empty()); }); if (stop || over) return; }
            if (client) begin(nullptr);
            for (;;) {
                std::deque<std::string> arrived;
                {
                    std::unique_lock l(m);
                    auto idle = [&] { return !stop && !over && datagrams.empty() && (outbox.empty() || stream < 0); };
                    auto until = Clock::now() + std::chrono::seconds(1);
                    if (conn) {
                        auto due = ngtcp2_conn_get_expiry2(conn), now = stamp();
                        until = std::min(until, Clock::now() + std::chrono::nanoseconds(due <= now ? 0 : std::min<uint64_t>(due - now, 1000000000ull)));
                    }
                    // A wait takes at least about a millisecond on Windows. Pacing often asks for less.
                    if (until - Clock::now() > std::chrono::microseconds(700)) wake.wait_until(l, until, [&] { return !idle(); });
                    else if (idle() && until > Clock::now()) { l.unlock(); std::this_thread::yield(); l.lock(); }
                    if (stop || over) break;
                    arrived.swap(datagrams);
                    while (stream >= 0 && !outbox.empty()) { queue(std::move(outbox.front())); outbox.pop_front(); }
                    outboxBytes = 0; for (auto& f : outbox) outboxBytes += f->size();
                }
                for (auto& d : arrived) {
                    if (!conn) {
                        ngtcp2_pkt_hd first;
                        if (ngtcp2_accept(&first, (const uint8_t*)d.data(), d.size()) != 0) continue;
                        begin(&first);
                    }
                    ngtcp2_pkt_info info{};
                    int rc = ngtcp2_conn_read_pkt(conn, &path, &info, (const uint8_t*)d.data(), d.size(), stamp());
                    if (rc == NGTCP2_ERR_DRAINING || rc == NGTCP2_ERR_CLOSING) throw std::runtime_error("The other side closed the fast connection");
                    if (rc != 0) throw std::runtime_error(std::string("The fast connection stopped: ") + ngtcp2_strerror(rc));
                }
                if (!conn) { need(Clock::now() - began < std::chrono::seconds(60), "The fast connection timed out"); continue; }
                if (auto now = stamp(); ngtcp2_conn_get_expiry2(conn) <= now)
                    if (int rc = ngtcp2_conn_handle_expiry(conn, now); rc != 0) throw std::runtime_error(std::string("The fast connection stopped: ") + ngtcp2_strerror(rc));
                write();
                ngtcp2_conn_info i{}; ngtcp2_conn_get_conn_info2(conn, &i);
                std::lock_guard l(m); holding = size_t(end - written);
                figures = {i.smoothed_rtt / 1e6, i.min_rtt / 1e6, i.cwnd, i.bytes_in_flight, i.pkt_sent, i.pkt_lost};
            }
            if (conn) {                                        // tell the other side, so it doesn't wait for a timeout
                char packet[MaxPacket]; ngtcp2_ccerr bye; ngtcp2_ccerr_default(&bye);
                auto n = ngtcp2_conn_write_connection_close(conn, nullptr, nullptr, (uint8_t*)packet, sizeof packet, &bye, stamp());
                if (n > 0) { std::lock_guard l(sm); ++backlog; sending.emplace_back(packet, (size_t)n); }
            }
        } catch (const std::exception& e) { std::lock_guard l(m); end_(e.what()); }
    }
    void go() { sender = std::thread([this] { sendLoop(); }); thread = std::thread([this] { run(); }); }
    ~Impl() {
        { std::lock_guard l(m); stop = true; }
        wake.notify_one();
        if (thread.joinable()) thread.join();
        { std::lock_guard l(sm); sendStop = true; }
        sendWake.notify_one();
        if (sender.joinable()) sender.join();
        if (agent) juice_destroy(agent);                       // no callback runs after this
        if (ssl) SSL_set_app_data(ssl, nullptr);
        if (conn) ngtcp2_conn_del(conn);
        if (session) ngtcp2_crypto_ossl_ctx_del(session);
        if (ssl) SSL_free(ssl);
        if (tls) SSL_CTX_free(tls);
    }
};

Quic::Quic(const std::string& ice, bool client) : p(std::make_unique<Impl>(client)) {
    p->prepare(ice);
    need(juice_gather_candidates(p->agent) >= 0, "Cannot find addresses for the fast connection");
    p->go();
}
Quic::Quic(const std::string& ice, bool client, const Description& remote) : p(std::make_unique<Impl>(client)) {
    p->prepare(ice);
    p->remote(remote);                                         // before gathering: this side answers
    need(juice_gather_candidates(p->agent) >= 0, "Cannot find addresses for the fast connection");
    p->go();
}
Quic::~Quic() = default;
bool Quic::described() const { std::lock_guard l(p->m); return p->gathered; }
Quic::Description Quic::local() const { std::lock_guard l(p->m); return p->here; }
void Quic::setRemote(const Description& d) { p->remote(d); p->wake.notify_one(); }
bool Quic::ready() const { std::lock_guard l(p->m); return p->open; }
bool Quic::dead() const { std::lock_guard l(p->m); return p->over; }
Quic::Stats Quic::stats() const { std::lock_guard l(p->m); return p->figures; }
std::string Quic::why() const { std::lock_guard l(p->m); return p->reason; }
size_t Quic::unsent() const { std::lock_guard l(p->m); return p->outboxBytes + p->holding; }
void Quic::fail(const std::string& why) { std::lock_guard l(p->m); p->end_(why); }
void Quic::send(Frame f) {
    { std::lock_guard l(p->m); if (p->over) return; p->outboxBytes += f->size(); p->outbox.push_back(std::move(f)); }
    p->wake.notify_one();
}
std::vector<std::string> Quic::take(size_t bytes) {
    std::vector<std::string> out;
    std::lock_guard l(p->m);
    while (!p->inbox.empty() && bytes) {
        auto n = p->inbox.front().size();
        bytes -= std::min(bytes, n); p->inboxBytes -= n;
        out.push_back(std::move(p->inbox.front())); p->inbox.pop_front();
    }
    return out;
}
}
