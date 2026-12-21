#include "swarm.hpp"
#include <algorithm>

namespace crane::distribution {
using tuf::Err;
using tuf::Error;

std::string whyNot(const Provider& p, const Job& j) {
    auto user = j.user();
    auto device = j.device();
    if (p.kind == "github") {
        if (!user.allowGithub) return "you turned this source off";
        if (j.audience == "private") return "a public host can never serve a private release";   // never a way around a private restriction
        return "";
    }
    if (p.kind != "peer") return "unknown source kind";
    if (!user.allowPeers) return "you turned peer sources off";
    if (device.metered) return "this device is on a metered connection";
    if (device.batterySaver) return "this device is in battery saver";
    if (j.audience == "private") {
        if (p.scope != Scope::Network || p.network != j.network) return "this peer is not part of the release's network";
        if (!j.member || !j.member(j.network)) return "this device is no longer in the network";
        return "";
    }
    if (p.scope == Scope::Network && (!j.member || !j.member(p.network))) return "this device is no longer in that network";
    return "";
}

Swarm::Swarm(Job job, std::vector<Provider> providers) : job_(std::move(job)), providers_(std::move(providers)), map_(release::chunkMapOf(job_.descriptor)) {
    if (map_.sha256.empty() && job_.descriptor.length > 0) throw Error(Err::Unsupported, "mixed delivery needs a signed chunk map");
    if((job_.audience!="public"&&job_.audience!="private")||(job_.audience=="private"&&job_.network.empty()))
        throw Error(Err::Denied,"Invalid distribution scope");
    for (auto& p : providers_) {
        if(!p.source||p.id.empty()||stats_.count(p.id))throw Error(Err::Malformed,"Invalid provider");
        stats_[p.id];
    }
}

std::string Swarm::readRange(const std::string& path, uint64_t offset, uint64_t length) {
    commitCheck();
    if(path!=job_.descriptor.path||!map_.chunkSize||offset%map_.chunkSize||offset>=uint64_t(job_.descriptor.length)||
       length!=std::min(map_.chunkSize,uint64_t(job_.descriptor.length)-offset))
        throw Error(Err::Malformed,"Range does not match the signed chunk map");
    if (job_.revoked && job_.revoked()) throw Error(Err::Revoked, "these bytes were withdrawn by their publisher");
    size_t index = map_.chunkSize ? (size_t)(offset / map_.chunkSize) : 0;
    std::string want = map_.sha256.empty() ? job_.descriptor.sha256 : map_.sha256.at(index);
    // every source is looked at fresh each time, so a changed restriction or a banned provider takes effect on the next chunk
    std::vector<size_t> usable;
    std::vector<std::string> reasons;
    for (size_t i = 0; i < providers_.size(); ++i) {
        auto& p = providers_[i];
        if (stats_[p.id].banned) { reasons.push_back(p.id + ": sent corrupt data repeatedly"); continue; }
        if (badChunk_.count({p.id, index})) { reasons.push_back(p.id + ": sent wrong bytes for this chunk"); continue; }
        auto why = whyNot(p, job_);
        if (!why.empty()) { dropped_[p.id]=why; reasons.push_back(p.id + ": " + why); continue; }
        dropped_.erase(p.id);
        usable.push_back(i);
    }
    if (usable.empty()) throw Error(Err::Denied, "no permitted source for this download. " + (reasons.empty() ? std::string("none configured") : reasons[0]));
    std::rotate(usable.begin(), usable.begin() + (long)(index % usable.size()), usable.end());   // spread chunks across sources
    std::string lastFailure;
    for (auto i : usable) {
        auto& p = providers_[i];
        auto& st = stats_[p.id];
        std::string bytes;
        commitCheck();
        if(auto reason=whyNot(p,job_);!reason.empty()){dropped_[p.id]=reason;continue;}
        try {
            bytes = p.source->readRange(path, offset, length);
        } catch (const std::exception& e) {
            ++st.failures;
            lastFailure = p.id + ": " + e.what();
            continue;
        }
        commitCheck();
        if(auto reason=whyNot(p,job_);!reason.empty()){dropped_[p.id]=reason;continue;}
        {
            if (bytes.size() == length && tuf::sha256Hex(bytes) == want) { ++st.chunks; st.bytes += length; return bytes; }
            ++st.corrupt;                                                     // wrong bytes are never returned or kept
            badChunk_[{p.id, index}] = true;
            if (st.corrupt >= BanAfterCorrupt) st.banned = true;
            lastFailure = p.id + " sent bytes that do not match the signed hash";
        }
    }
    throw Error(Err::Transport, "waiting for a source for part " + std::to_string(index + 1) + " (" + lastFailure + ")");
}

void Swarm::commitCheck() const {
    if (job_.revoked && job_.revoked()) throw Error(Err::Revoked, "these bytes were withdrawn by their publisher");
    if (job_.audience == "private" && (!job_.member || !job_.member(job_.network)))
        throw Error(Err::Denied, "this device left the network before the private release could be activated");
}

std::string Seeder::allow(const SeedRequest& r, int64_t now, const DevicePolicy& device, bool revoked) {
    if (!consent_.enabled) return "seeding is off";                          // the default
    if (consent_.until && now >= consent_.until) return "seeding consent expired";
    if (revoked) return "this release was withdrawn";
    if (device.metered) return "metered connection";
    if (device.batterySaver) return "battery saver";
    if (r.audience == "private") {
        if (consent_.scope != Scope::Network) return "seeding is limited to public releases";
        if (!member_ || !member_(r.network, r.requester)) return "the requester is not allowed in this network";
    }
    if (second_ != now) { second_ = now; spent_ = 0; }
    if (spent_ + r.bytes > consent_.capBytesPerSecond) return "the bandwidth cap was reached";
    spent_ += r.bytes;
    return "";
}
}
