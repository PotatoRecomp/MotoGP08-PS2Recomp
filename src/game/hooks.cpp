#include "app/app.h"
#include "app/menu.h"
#include "audio/audio.h"
#include "cpu/ee_abi.h"
#include "cpu/ee_ops.h"
#include "core/input.h"
#include "core/log.h"
#include "elf/iso9660.h"
#include "hw/dmac.h"
#include "hw/gif_gs.h"
#include "hw/gs_ext.h"
#include "hw/gs_hw_stream.h"
#include "hw/spu2.h"
#include "kernel/hle_install.h"
#include "kernel/runtime.h"
#include "kernel/scheduler.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace motogp {
namespace {

using ps2::CpuContext;
using ps2::RecompFn;
namespace mem = ps2::mem;

struct SifCmdHandlerEntry {
    uint32_t handler = 0;
    uint32_t harg = 0;
};

std::unordered_map<uint32_t, SifCmdHandlerEntry> g_sif_cmd_handlers;

uint32_t g_rwa_cb = 0;
uint32_t g_rwa_arg = 0;
uint32_t g_rwa_next_handle = 0x00190000u;
std::unordered_set<uint32_t> g_rwa_logged_cmds;
bool g_rwa_suspended = false;
bool g_rwa_silent_block_ready = false;
uint32_t g_rwa_voice_starts = 0;

// Silent stop ADPCM block with flags 0x01 below RWA 0x5400 wave heap.
constexpr uint32_t kRwaSilentStopAddr = 0x4FF0u;

struct RwaVoiceShadow {
    uint32_t ssa = 0;
    uint32_t lsa = kRwaSilentStopAddr;
    bool loop = false;
    bool was_loop = false;
    bool playing = false;
};

std::array<RwaVoiceShadow, 48> g_rwa_voices{};

constexpr uint32_t kMaxRwaStreams = 8u;

struct RwaStreamSlot {
    bool in_use = false;
    uint32_t handle = 0;
    uint32_t ee_stream = 0;
    uint32_t ee_status_buf = 0;
    uint32_t iop_buf = 0;
    uint32_t audio_voice_id = 0;
    uint32_t last_ack_seq = 0;

    bool file_open = false;
    bool routes_dirty = false;
    std::string file_path;
    ps2::host::IsoFileEntry iso_entry{};
    uint32_t data_offset = 0x800u;
    uint32_t data_size = 0;
    uint32_t cluster_size = 0x4800u;
    uint32_t ch_interleave = 0x2400u;
    uint32_t sample_rate = 44094u;
    uint32_t channels = 2u;
    uint32_t samples_per_cluster = 16128u;
    uint32_t total_samples = 0;

    bool playing = false;
    bool loop = true;
    float vol_master = 1.0f;
    float vol_sub = 1.0f;
    uint32_t vol_q16 = 65535u;
    double play_sample_pos = 0.0;
    uint64_t play_samples_elapsed = 0;
    uint64_t decoded_samples_total = 0;
    std::chrono::steady_clock::time_point last_tick{};
    bool has_last_tick = false;

    uint32_t next_cluster_idx = 0;
    int32_t s1[2]{0, 0};
    int32_t s2[2]{0, 0};
    std::vector<uint8_t> cluster_raw;
    std::vector<int16_t> pending_pcm;
    size_t pending_pos = 0;

    void reset_decoder(uint32_t target_sample) {
        if (samples_per_cluster == 0) samples_per_cluster = 16128u;
        next_cluster_idx = target_sample / samples_per_cluster;
        s1[0] = s1[1] = 0;
        s2[0] = s2[1] = 0;
        pending_pcm.clear();
        pending_pos = 0;
        play_sample_pos = static_cast<double>(target_sample);
        play_samples_elapsed = 0;
        decoded_samples_total = 0;
        has_last_tick = false;
    }

    float effective_gain() const {
        return std::clamp(vol_master * vol_sub, 0.0f, 1.0f);
    }
};

std::array<RwaStreamSlot, kMaxRwaStreams> g_rwa_streams{};

constexpr int32_t kVagFilterPos[5] = {0, 60, 115, 98, 122};
constexpr int32_t kVagFilterNeg[5] = {0, 0, -52, -55, -60};

void decode_vag_channel(const uint8_t* src, uint32_t bytes, int32_t& s1, int32_t& s2,
                        int16_t* dst_interleaved, uint32_t ch_idx, uint32_t dst_stride_samples) {
    const uint32_t blocks = bytes / 16u;
    uint32_t out_idx = 0;
    for (uint32_t b = 0; b < blocks; ++b) {
        const uint8_t* blk = src + b * 16u;
        const uint8_t sf = blk[0];
        int shift = sf & 0x0Fu;
        if (shift > 12) shift = 9;
        const int filt = std::min<int>((sf >> 4) & 0x07u, 4);
        const int32_t f0 = kVagFilterPos[filt];
        const int32_t f1 = kVagFilterNeg[filt];
        for (int i = 0; i < 28; ++i) {
            const uint8_t byte = blk[2 + (i >> 1)];
            int32_t nib = (i & 1) ? static_cast<int32_t>(byte >> 4) : static_cast<int32_t>(byte & 0x0Fu);
            if (nib >= 8) nib -= 16;
            int32_t smp = (nib << 12) >> shift;
            smp += (s1 * f0 + s2 * f1 + 32) >> 6;
            smp = std::clamp(smp, -32768, 32767);
            s2 = s1;
            s1 = smp;
            dst_interleaved[out_idx * dst_stride_samples + ch_idx] = static_cast<int16_t>(smp);
            ++out_idx;
        }
    }
}

uint32_t read_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t read_le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

std::string normalize_rws_path(const std::string& raw) {
    std::string p = raw;
    auto colon = p.find(':');
    if (colon != std::string::npos) p = p.substr(colon + 1);
    for (char& ch : p) {
        if (ch == '\\') ch = '/';
    }
    while (!p.empty() && p.front() == '/') p.erase(p.begin());
    auto semi = p.find(';');
    if (semi != std::string::npos) p.resize(semi);
    return p;
}

std::string read_cstr(CpuContext& c, uint32_t addr, size_t max_len = 256);

bool rwa_stream_open_file(CpuContext& ctx, RwaStreamSlot& st, const std::string& raw_path) {
    if (ctx.rt && ctx.rt->audio) {
        ctx.rt->audio->stop_voice(st.audio_voice_id);
    }
    st.file_open = false;
    st.playing = false;
    st.file_path = raw_path;
    if (!ctx.rt || !ctx.rt->iso || raw_path.empty()) return false;

    const std::string clean = normalize_rws_path(raw_path);
    auto opt = ctx.rt->iso->find_file(clean);
    if (!opt) {
        auto slash = clean.find_last_of('/');
        const std::string base = (slash != std::string::npos) ? clean.substr(slash + 1) : clean;
        opt = ctx.rt->iso->find_file("MUSIC/PS2/" + base);
        if (!opt) {
            LOGW("[RWA-STREAM] Failed to locate RWS '%s' (clean='%s')", raw_path.c_str(), clean.c_str());
            return false;
        }
    }
    const ps2::host::IsoFileEntry entry = *opt;

    uint8_t hdr_buf[2064]{};
    const size_t got = ctx.rt->iso->read_file_bytes(entry, 0, hdr_buf, sizeof(hdr_buf));
    if (got < 256u) {
        LOGW("[RWA-STREAM] RWS header too short (%zu bytes) for '%s'", got, clean.c_str());
        return false;
    }

    st.iso_entry = entry;
    st.data_offset = 0x800u;
    st.data_size = (entry.size > 0x800u) ? static_cast<uint32_t>(entry.size - 0x800u) : 0u;
    st.cluster_size = 0x4800u;
    st.ch_interleave = 0x2400u;
    st.sample_rate = 44094u;
    st.channels = 2u;

    if (read_le32(hdr_buf + 0) == 0x0000080Du && read_le32(hdr_buf + 12) == 0x0000080Eu) {
        const uint32_t hsz = read_le32(hdr_buf + 16);
        const uint32_t d_off = 24u + hsz;
        if (d_off + 12u <= got && read_le32(hdr_buf + d_off) == 0x0000080Fu) {
            st.data_offset = d_off + 12u;
            st.data_size = read_le32(hdr_buf + d_off + 4u);
        }
        if (hsz >= 0xE0u) {
            const uint8_t* h = hdr_buf + 24u;
            const uint32_t cl = read_le32(h + 0xB4u);
            const uint16_t il = read_le16(h + 0xBCu);
            const uint32_t sr = read_le32(h + 0xCCu);
            const uint8_t ch = h[0xD9u];
            if (cl >= 32u && cl <= 0x40000u) st.cluster_size = cl;
            if (il >= 16u && il <= st.cluster_size) st.ch_interleave = il;
            if (sr >= 8000u && sr <= 48000u) st.sample_rate = sr;
            if (ch == 1u || ch == 2u) st.channels = ch;
        }
    }

    if (st.channels == 1u) {
        st.ch_interleave = st.cluster_size;
    } else if (st.ch_interleave * 2u > st.cluster_size) {
        st.ch_interleave = st.cluster_size / 2u;
    }
    st.samples_per_cluster = (st.ch_interleave / 16u) * 28u;
    const uint32_t num_clusters = (st.cluster_size > 0) ? (st.data_size / st.cluster_size) : 0u;
    st.total_samples = num_clusters * st.samples_per_cluster;
    st.file_open = (st.total_samples > 0);
    st.vol_master = 1.0f;
    st.vol_sub = 1.0f;
    st.vol_q16 = 65535u;
    st.routes_dirty = true;
    st.reset_decoder(0u);

    if (st.ee_stream != 0) {
        mem::write32(ctx, st.ee_stream + 8000u, 0u);
        mem::write32(ctx, st.ee_stream + 8004u, 2u);
        mem::write32(ctx, st.ee_stream + 8008u, 1u);
        const uint32_t route_bases[2] = {st.ee_stream + 4888u, st.ee_stream + 728u};
        for (uint32_t rb : route_bases) {
            mem::write32(ctx, rb + 0u, 0u);
            mem::write32(ctx, rb + 4u, 0u);
            mem::write32(ctx, rb + 8u, 0u);
            mem::write32(ctx, rb + 12u, 0x01000000u);
            mem::write32(ctx, rb + 16u, 0u);
            mem::write32(ctx, rb + 20u, 1u);
            mem::write32(ctx, rb + 24u, 1u);
            mem::write32(ctx, rb + 28u, 0x01000000u);
        }
    }

    LOGR("[RWA-STREAM] Opened '%s' rate=%u ch=%u cluster=0x%x interleave=0x%x total_samples=%u (%.1fs)",
         clean.c_str(), st.sample_rate, st.channels, st.cluster_size, st.ch_interleave,
         st.total_samples, st.sample_rate ? static_cast<double>(st.total_samples) / st.sample_rate : 0.0);
    return st.file_open;
}

bool rwa_stream_decode_next_cluster(CpuContext& ctx, RwaStreamSlot& st) {
    if (!st.file_open || !ctx.rt || !ctx.rt->iso || st.cluster_size == 0) return false;
    const uint32_t num_clusters = st.data_size / st.cluster_size;
    if (num_clusters == 0) return false;

    if (st.next_cluster_idx >= num_clusters) {
        if (!st.loop) return false;
        st.next_cluster_idx = 0;
        st.s1[0] = st.s1[1] = 0;
        st.s2[0] = st.s2[1] = 0;
    }

    st.cluster_raw.resize(st.cluster_size);
    const uint64_t off = static_cast<uint64_t>(st.data_offset) +
                         static_cast<uint64_t>(st.next_cluster_idx) * st.cluster_size;
    const size_t got = ctx.rt->iso->read_file_bytes(st.iso_entry, off, st.cluster_raw.data(), st.cluster_size);
    if (got < st.cluster_size) return false;
    ++st.next_cluster_idx;

    st.pending_pcm.resize(static_cast<size_t>(st.samples_per_cluster) * 2u);
    st.pending_pos = 0;
    if (st.channels == 2u) {
        decode_vag_channel(st.cluster_raw.data(), st.ch_interleave, st.s1[0], st.s2[0],
                           st.pending_pcm.data(), 0u, 2u);
        decode_vag_channel(st.cluster_raw.data() + st.ch_interleave, st.ch_interleave, st.s1[1], st.s2[1],
                           st.pending_pcm.data(), 1u, 2u);
    } else {
        decode_vag_channel(st.cluster_raw.data(), st.ch_interleave, st.s1[0], st.s2[0],
                           st.pending_pcm.data(), 0u, 2u);
        for (uint32_t i = 0; i < st.samples_per_cluster; ++i) {
            st.pending_pcm[i * 2u + 1u] = st.pending_pcm[i * 2u + 0u];
        }
    }
    return true;
}

void rwa_stream_write_status(CpuContext& ctx, RwaStreamSlot& st) {
    if (st.ee_status_buf == 0) return;
    const uint32_t sb = st.ee_status_buf;
    uint32_t state = 9u;
    if (st.file_open) {
        state = st.playing ? 6u : 5u;
    }
    mem::write32(ctx, sb + 0u, state);
    mem::write32(ctx, sb + 4u, st.file_open ? 1u : 0u);
    mem::write32(ctx, sb + 8u, st.file_open ? 1u : 0u);
    mem::write32(ctx, sb + 12u, st.sample_rate);
    mem::write32(ctx, sb + 16u, st.vol_q16);
    mem::write32(ctx, sb + 20u, 0u);
    mem::write32(ctx, sb + 28u, static_cast<uint32_t>(st.play_sample_pos));
    mem::write32(ctx, sb + 196u, st.routes_dirty ? 2u : 0u);
    st.routes_dirty = false;
    mem::write32(ctx, sb + 200u, st.last_ack_seq);
}

void rwa_streams_tick(CpuContext& ctx) {
    const auto now = std::chrono::steady_clock::now();
    for (auto& st : g_rwa_streams) {
        if (!st.in_use || st.ee_stream == 0) continue;

        const uint32_t cur_seq = mem::read32(ctx, st.ee_stream + 3800u);
        if (cur_seq != st.last_ack_seq) {
            const uint32_t snap = st.ee_stream + 4224u;
            const uint32_t ctrl = snap + 640u;
            const uint32_t flags = mem::read32(ctx, ctrl + 0u);

            if (flags & 0x04u) {
                const uint32_t file_ptr = mem::read32(ctx, ctrl + 8u);
                if (file_ptr != 0) {
                    const uint32_t open_type = mem::read32(ctx, snap + 4u);
                    if (open_type == 1u) {
                        const std::string path = read_cstr(ctx, snap + 36u, 256u);
                        rwa_stream_open_file(ctx, st, path);
                    } else {
                        LOGR("[RWA-STREAM] Open ignored: open_type=%u file_ptr=0x%08x", open_type, file_ptr);
                    }
                } else {
                    if (ctx.rt && ctx.rt->audio) ctx.rt->audio->stop_voice(st.audio_voice_id);
                    if (st.file_open) LOGR("[RWA-STREAM] Closed '%s'", st.file_path.c_str());
                    st.file_open = false;
                    st.playing = false;
                    st.file_path.clear();
                }
                mem::write32(ctx, ctrl + 0u, flags & ~0x04u);
            }

            if (flags & 0x08u) {
                if (st.file_open) {
                    const uint32_t pos_val = mem::read32(ctx, snap + 452u);
                    const uint32_t unit = mem::read32(ctx, snap + 456u);
                    uint32_t target_smp = 0;
                    if (unit == 1u) {
                        const double sec = static_cast<double>(pos_val >> 10) +
                                           static_cast<double>(pos_val & 1023u) / 1024.0;
                        target_smp = static_cast<uint32_t>(std::max(0.0, sec * static_cast<double>(st.sample_rate)));
                    } else {
                        target_smp = pos_val;
                    }
                    if (st.total_samples > 0 && target_smp >= st.total_samples) {
                        target_smp = st.loop ? (target_smp % st.total_samples) : (st.total_samples - 1u);
                    }
                    if (ctx.rt && ctx.rt->audio) ctx.rt->audio->stop_voice(st.audio_voice_id);
                    st.reset_decoder(target_smp);
                }
            }

            if (flags & 0x10u) {
                const uint32_t gl_q24 = mem::read32(ctx, ctrl + 24u + 0u * 16u + 12u);
                const uint32_t gr_q24 = mem::read32(ctx, ctrl + 24u + 1u * 16u + 12u);
                const float gl = static_cast<float>(gl_q24) / 16777216.0f;
                const float gr = static_cast<float>(gr_q24) / 16777216.0f;
                st.vol_sub = std::clamp(std::max(gl, gr), 0.0f, 1.0f);
                if (ctx.rt && ctx.rt->audio) {
                    ctx.rt->audio->set_voice_volume(st.audio_voice_id, st.effective_gain());
                }
            }

            if (flags & 0x20u) {
                const uint32_t vraw = mem::read32(ctx, ctrl + 16u);
                if (vraw <= 65536u) {
                    st.vol_q16 = std::min(vraw, 65535u);
                    st.vol_master = static_cast<float>(st.vol_q16) / 65535.0f;
                } else if (vraw >= 0x38000000u && vraw <= 0x40000000u) {
                    float vf = 1.0f;
                    std::memcpy(&vf, &vraw, sizeof(vf));
                    st.vol_master = std::clamp(vf, 0.0f, 1.0f);
                    st.vol_q16 = static_cast<uint32_t>(std::lround(st.vol_master * 65535.0f));
                } else {
                    st.vol_q16 = 65535u;
                    st.vol_master = 1.0f;
                }
                if (ctx.rt && ctx.rt->audio) {
                    ctx.rt->audio->set_voice_volume(st.audio_voice_id, st.effective_gain());
                }
            }

            if (flags & 0x40u) {
                st.loop = (mem::read32(ctx, ctrl + 20u) != 0u);
            }

            if (flags & 0x80u) {
                const uint32_t mode = mem::read32(ctx, ctrl + 4u);
                if (mode == 2u && st.file_open) {
                    if (!st.playing) {
                        st.playing = true;
                        st.has_last_tick = false;
                        LOGR("[RWA-STREAM] PLAY '%s' pos=%u/%u loop=%d vol=%.2f susp=%d",
                             st.file_path.c_str(), static_cast<uint32_t>(st.play_sample_pos),
                             st.total_samples, st.loop ? 1 : 0, st.effective_gain(), g_rwa_suspended ? 1 : 0);
                    }
                    if (ctx.rt && ctx.rt->audio) {
                        ctx.rt->audio->pause_voice(st.audio_voice_id, g_rwa_suspended);
                    }
                } else {
                    if (st.playing) {
                        st.playing = false;
                        st.has_last_tick = false;
                        if (ctx.rt && ctx.rt->audio) {
                            ctx.rt->audio->stop_voice(st.audio_voice_id);
                        }
                        st.reset_decoder(static_cast<uint32_t>(st.play_sample_pos));
                    }
                }
            }

            st.last_ack_seq = cur_seq;
        }

        if (st.file_open && st.playing && !g_rwa_suspended && ctx.rt && ctx.rt->audio) {
            double dt = 0.0;
            if (st.has_last_tick) {
                dt = std::chrono::duration<double>(now - st.last_tick).count();
                if (dt < 0.0) dt = 0.0;
                if (dt > 0.1) dt = 0.1;
            }
            st.last_tick = now;
            st.has_last_tick = true;

            const double adv = dt * static_cast<double>(st.sample_rate);
            st.play_sample_pos += adv;
            st.play_samples_elapsed += static_cast<uint64_t>(adv);

            if (st.total_samples > 0 && st.play_sample_pos >= static_cast<double>(st.total_samples)) {
                if (st.loop) {
                    st.play_sample_pos = std::fmod(st.play_sample_pos, static_cast<double>(st.total_samples));
                } else {
                    st.play_sample_pos = static_cast<double>(st.total_samples);
                    st.playing = false;
                }
            }

            constexpr uint64_t kLookahead = 8192u;
            const uint64_t target_decoded = st.play_samples_elapsed + kLookahead;
            int safety = 0;
            while (st.playing && st.decoded_samples_total < target_decoded && safety++ < 8) {
                const size_t avail = (st.pending_pcm.size() / 2u) - st.pending_pos;
                if (avail == 0) {
                    if (!rwa_stream_decode_next_cluster(ctx, st)) {
                        st.playing = false;
                        break;
                    }
                    continue;
                }
                const size_t chunk = std::min<size_t>(avail, 2048u);
                ctx.rt->audio->push_stream_pcm16(
                    st.audio_voice_id,
                    st.pending_pcm.data() + st.pending_pos * 2u,
                    chunk,
                    st.sample_rate,
                    st.effective_gain());
                st.pending_pos += chunk;
                st.decoded_samples_total += chunk;
            }
        } else {
            st.has_last_tick = false;
        }

        rwa_stream_write_status(ctx, st);
    }
}

void rwa_sync_voices(CpuContext& ctx, uint32_t snap_addr) {
    if (!ctx.rt || !ctx.rt->spu2 || snap_addr == 0) return;
    auto* spu = ctx.rt->spu2.get();

    if (!g_rwa_silent_block_ready) {
        static constexpr uint8_t kSilentStopBlock[16] = {
            0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
            0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        };
        spu->write_ram(kRwaSilentStopAddr, kSilentStopBlock, sizeof(kSilentStopBlock));
        g_rwa_silent_block_ready = true;
    }

    if (!g_rwa_suspended) {
        spu->set_param(0x0900u, 0x3FFFu);
        spu->set_param(0x0A00u, 0x3FFFu);
        spu->set_param(0x0901u, 0x3FFFu);
        spu->set_param(0x0A01u, 0x3FFFu);
    }

    const uint32_t pre_endx[2] = {
        spu->get_switch(0x1700u),
        spu->get_switch(0x1701u),
    };
    uint32_t kon[2] = {0u, 0u};

    for (uint32_t i = 0; i < 48u; ++i) {
        const uint32_t vbase = snap_addr + i * 32u;
        const uint32_t state = mem::read32(ctx, vbase + 0u);
        const uint32_t ssa = mem::read32(ctx, vbase + 4u);
        const uint32_t lsa = mem::read32(ctx, vbase + 8u);
        const uint32_t hz = mem::read32(ctx, vbase + 12u);
        const uint32_t vol_pack = mem::read32(ctx, vbase + 16u);
        const uint32_t start_off = mem::read32(ctx, vbase + 24u);
        const uint32_t flags = mem::read32(ctx, vbase + 28u);

        const uint32_t core = i / 24u;
        const uint32_t v = i % 24u;
        const uint16_t entry_v = static_cast<uint16_t>((v << 1) | core);
        auto& sh = g_rwa_voices[i];

        int32_t vl = static_cast<int16_t>((vol_pack >> 16) & 0xFFFFu);
        int32_t vr = static_cast<int16_t>(vol_pack & 0xFFFFu);
        vl = std::clamp(vl >> 1, -16383, 16383);
        vr = std::clamp(vr >> 1, -16383, 16383);
        if (flags & 2u) vl = -vl;
        if (flags & 4u) vr = -vr;
        if (hz == 0 || g_rwa_suspended) {
            vl = 0;
            vr = 0;
        }

        const uint16_t spu_pitch = (hz == 0)
            ? 0u
            : static_cast<uint16_t>(std::clamp<uint64_t>(
                  (static_cast<uint64_t>(hz) * 4096ull + 24000ull) / 48000ull, 1ull, 0x3FFFull));

        if (state == 2u) {
            const bool valid_ssa = (ssa >= 0x5000u && ssa < 0x200000u);
            const uint32_t start_bytes = (start_off / 28u) * 16u;
            const uint32_t eff_ssa = (ssa + start_bytes) & 0x1FFFF0u;
            const bool loop = (flags & 1u) != 0u;
            const uint32_t eff_lsa = loop
                ? ((lsa >= 0x5000u && lsa < 0x200000u) ? (lsa & 0x1FFFF0u) : eff_ssa)
                : kRwaSilentStopAddr;
            if (valid_ssa && !g_rwa_suspended) {
                spu->set_addr(static_cast<uint16_t>(0x2000u | entry_v), eff_ssa);
                spu->set_addr(static_cast<uint16_t>(0x2100u | entry_v), eff_lsa);
                spu->set_param(static_cast<uint16_t>(0x0000u | entry_v), static_cast<uint16_t>(vl));
                spu->set_param(static_cast<uint16_t>(0x0100u | entry_v), static_cast<uint16_t>(vr));
                spu->set_param(static_cast<uint16_t>(0x0200u | entry_v), spu_pitch);
                spu->set_param(static_cast<uint16_t>(0x0300u | entry_v), 0x80FFu);
                spu->set_param(static_cast<uint16_t>(0x0400u | entry_v), 0x1FC0u);
                kon[core] |= (1u << v);
                sh.ssa = eff_ssa;
                sh.lsa = eff_lsa;
                sh.loop = loop;
                sh.was_loop = loop;
                sh.playing = true;
                if (++g_rwa_voice_starts <= 12u) {
                    LOGI("[RWA-SPU2] KeyOn v=%u ssa=0x%06x lsa=0x%06x hz=%u pitch=0x%04x vol=(%d,%d) loop=%d",
                         i, eff_ssa, eff_lsa, hz, spu_pitch, vl, vr, sh.loop ? 1 : 0);
                }
            } else {
                if (sh.playing || spu->is_voice_active(static_cast<int>(i))) {
                    spu->stop_voice_immediate(static_cast<int>(i));
                }
                sh.playing = false;
            }
        } else if (state == 4u) {
            const bool loop = (flags & 1u) != 0u;
            const uint32_t eff_lsa = loop
                ? ((lsa >= 0x5000u && lsa < 0x200000u) ? (lsa & 0x1FFFF0u) : sh.ssa)
                : kRwaSilentStopAddr;
            spu->set_param(static_cast<uint16_t>(0x0000u | entry_v), static_cast<uint16_t>(vl));
            spu->set_param(static_cast<uint16_t>(0x0100u | entry_v), static_cast<uint16_t>(vr));
            spu->set_param(static_cast<uint16_t>(0x0200u | entry_v), spu_pitch);
            spu->set_addr(static_cast<uint16_t>(0x2100u | entry_v), eff_lsa);
            sh.was_loop = sh.was_loop || loop;
            sh.lsa = eff_lsa;
            sh.loop = loop;
        } else {
            if (sh.playing || spu->is_voice_active(static_cast<int>(i))) {
                spu->stop_voice_immediate(static_cast<int>(i));
                sh.playing = false;
            }
        }
    }

    for (uint32_t c = 0; c < 2u; ++c) {
        if (kon[c]) {
            spu->set_switch(static_cast<uint16_t>(0x1500u | c), kon[c]);
            // Override block 0's 0x06 LOOP_START set during KeyOn.
            for (uint32_t v = 0; v < 24u; ++v) {
                if ((kon[c] & (1u << v)) == 0u) continue;
                const uint32_t i = c * 24u + v;
                const uint16_t entry_v = static_cast<uint16_t>((v << 1) | c);
                spu->set_addr(static_cast<uint16_t>(0x2100u | entry_v), g_rwa_voices[i].lsa);
            }
        }
    }

    if (g_rwa_arg != 0) {
        for (uint32_t i = 0; i < 48u; ++i) {
            const uint32_t core = i / 24u;
            const uint32_t v = i % 24u;
            const uint16_t entry_v = static_cast<uint16_t>((v << 1) | core);
            auto& sh = g_rwa_voices[i];
            const bool just_keyed_on = (kon[core] & (1u << v)) != 0u;
            bool active = spu->is_voice_active(static_cast<int>(i));
            const uint32_t nax = spu->get_addr(static_cast<uint16_t>(0x2200u | entry_v));
            if (active && !just_keyed_on && !sh.loop) {
                const bool reached_silent_stop = (nax == kRwaSilentStopAddr);
                const bool ended_oneshot = (!sh.was_loop && ((pre_endx[core] & (1u << v)) != 0u));
                if (reached_silent_stop || ended_oneshot) {
                    spu->stop_voice_immediate(static_cast<int>(i));
                    active = false;
                }
            }
            const uint32_t stopped = (!active && !just_keyed_on) ? 1u : 0u;
            const uint32_t cur_off = (active && nax >= sh.ssa) ? (((nax - sh.ssa) >> 4) * 28u) : 0u;
            const uint32_t fb_base = g_rwa_arg + 3328u + i * 32u;
            mem::write32(ctx, fb_base + 0u, stopped);
            mem::write32(ctx, fb_base + 20u, cur_off);
            if (stopped) sh.playing = false;
        }
    }
}

constexpr uint32_t kRtfsRpcSid = 0x00525446u;
constexpr uint32_t kMaxRtfsFiles = 64u;
std::atomic<bool> g_movie_is_bkg{false};

bool ends_with_ci(const std::string& s, const char* suffix) {
    const size_t slen = std::strlen(suffix);
    if (s.size() < slen) return false;
    const size_t off = s.size() - slen;
    for (size_t i = 0; i < slen; ++i) {
        if (std::tolower(static_cast<unsigned char>(s[off + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

bool contains_ci(const std::string& s, const char* needle) {
    const size_t nlen = std::strlen(needle);
    if (nlen == 0 || s.size() < nlen) return false;
    for (size_t i = 0; i + nlen <= s.size(); ++i) {
        size_t j = 0;
        while (j < nlen &&
               std::tolower(static_cast<unsigned char>(s[i + j])) ==
               std::tolower(static_cast<unsigned char>(needle[j]))) {
            ++j;
        }
        if (j == nlen) return true;
    }
    return false;
}

struct RtfsOpenFile {
    bool open = false;
    ps2::host::IsoFileEntry entry{};
    uint64_t cur_sector = 0;
};

std::array<RtfsOpenFile, kMaxRtfsFiles> g_rtfs_files{};

uint8_t* rdram_span(CpuContext& c, uint32_t addr, size_t len) {
    if (len == 0 || !c.rdram) return nullptr;
    const uint32_t hi = addr & 0xFE000000u;
    if (hi == 0x00000000u || hi == 0x20000000u || hi == 0x30000000u ||
        hi == 0x80000000u || hi == 0xA0000000u) {
        const uint32_t phys = addr & 0x01FFFFFFu;
        if (phys + len <= mem::kRdramSize) return c.rdram + phys;
    }
    return nullptr;
}

std::string read_cstr(CpuContext& c, uint32_t addr, size_t max_len) {
    if (addr == 0) return {};
    std::string out;
    out.reserve(64);
    for (size_t i = 0; i < max_len; ++i) {
        const uint8_t ch = mem::read8(c, addr + static_cast<uint32_t>(i));
        if (ch == 0) break;
        out.push_back(static_cast<char>(ch));
    }
    return out;
}

void call_guest_fn(CpuContext& c, uint32_t target,
                   uint32_t a0, uint32_t a1, uint32_t a2 = 0, uint32_t a3 = 0, uint32_t t0 = 0) {
    if (!c.rt || target == 0) return;
    RecompFn fn = c.rt->lookup_fn(target);
    if (!fn) {
        LOGW("[MotoGP08] call_guest_fn: target 0x%08x not found", target);
        return;
    }
    ps2::R128 saved_gpr[32];
    float saved_fpr[32];
    std::memcpy(saved_gpr, c.gpr, sizeof(saved_gpr));
    std::memcpy(saved_fpr, c.fpr, sizeof(saved_fpr));
    const auto saved_hi = c.hi;
    const auto saved_lo = c.lo;
    const uint32_t saved_sa = c.sa;
    const uint32_t saved_pc = c.pc;
    const float saved_facc = c.facc;
    const uint32_t saved_fcr31 = c.fcr31;

    c.gpr[29].u32[0] = (c.gpr[29].u32[0] - 64u) & ~15u;
    c.gpr[4].s64[0] = static_cast<int32_t>(a0);
    c.gpr[5].s64[0] = static_cast<int32_t>(a1);
    c.gpr[6].s64[0] = static_cast<int32_t>(a2);
    c.gpr[7].s64[0] = static_cast<int32_t>(a3);
    c.gpr[8].s64[0] = static_cast<int32_t>(t0);
    c.gpr[31].u32[0] = 0;

    fn(c);

    std::memcpy(c.gpr, saved_gpr, sizeof(saved_gpr));
    std::memcpy(c.fpr, saved_fpr, sizeof(saved_fpr));
    c.hi = saved_hi;
    c.lo = saved_lo;
    c.sa = saved_sa;
    c.pc = saved_pc;
    c.facc = saved_facc;
    c.fcr31 = saved_fcr31;
}

void signal_rtfs_complete(CpuContext& c, uint32_t fd) {
    auto it = g_sif_cmd_handlers.find(4u);
    if (it == g_sif_cmd_handlers.end() || it->second.handler == 0) {
        LOGW("[RTFS] SIF cmd 4 handler not registered!");
        return;
    }
    const uint32_t handler = it->second.handler;
    const uint32_t rtfs_obj = it->second.harg;
    const uint32_t files_base = mem::read32(c, rtfs_obj + 88u);
    uint32_t max_files = mem::read32(c, rtfs_obj + 4u);
    if (max_files == 0 || max_files > kMaxRtfsFiles) max_files = kMaxRtfsFiles;

    uint32_t ee_slot = fd;
    if (files_base != 0) {
        for (uint32_t i = 0; i < max_files; ++i) {
            if (mem::read32(c, files_base + i * 128u + 100u) == fd) {
                ee_slot = i;
                break;
            }
        }
    }

    const uint32_t saved_sp = c.gpr[29].u32[0];
    const uint32_t pkt_addr = (saved_sp - 32u) & ~15u;
    mem::write32(c, pkt_addr + 0u, 16u);
    mem::write32(c, pkt_addr + 4u, 0u);
    mem::write32(c, pkt_addr + 8u, 4u);
    mem::write32(c, pkt_addr + 12u, ee_slot & 0xFFu);

    c.gpr[29].u32[0] = pkt_addr;
    call_guest_fn(c, handler, pkt_addr, rtfs_obj);
    c.gpr[29].u32[0] = saved_sp;
}

void handle_rtfs_rpc(CpuContext& c, const ps2::hle::RpcCall& call) {
    if (call.recv != 0 && call.recv_size > 0 && call.recv_size <= 65536u) {
        const bool in_place = (call.send != 0) && ((call.send & 0x01FFFFFFu) == (call.recv & 0x01FFFFFFu));
        if (!in_place) {
            if (uint8_t* p = rdram_span(c, call.recv, call.recv_size)) {
                std::memset(p, 0, call.recv_size);
            }
        }
    }

    switch (call.fno) {
        case 1u: {
            LOGI("[RTFS] RPC Init -> 1");
            if (call.recv != 0 && call.recv_size >= 4u) {
                mem::write32(c, call.recv, 1u);
            }
            break;
        }
        case 3u: {
            const std::string raw_path = read_cstr(c, call.send, std::min<uint32_t>(call.send_size, 256u));
            int32_t fd = -1;
            uint32_t size = 0;
            if (c.rt && c.rt->iso) {
                if (auto found = c.rt->iso->find_file(raw_path)) {
                    for (uint32_t i = 0; i < kMaxRtfsFiles; ++i) {
                        if (!g_rtfs_files[i].open) {
                            g_rtfs_files[i].open = true;
                            g_rtfs_files[i].entry = *found;
                            g_rtfs_files[i].cur_sector = 0;
                            fd = static_cast<int32_t>(i);
                            size = found->size;
                            break;
                        }
                    }
                }
            }
            if (fd >= 0 && ends_with_ci(raw_path, ".pss")) {
                g_movie_is_bkg.store(contains_ci(raw_path, "menubkg"), std::memory_order_relaxed);
            }
            LOGI("[RTFS] Open(\"%s\") -> fd=%d size=%u", raw_path.c_str(), fd, size);
            if (call.recv != 0 && call.recv_size >= 8u) {
                mem::write32(c, call.recv + 0u, static_cast<uint32_t>(fd));
                mem::write32(c, call.recv + 4u, size);
            }
            break;
        }
        case 4u: {
            const uint32_t fd = mem::read32(c, call.send + 0u);
            if (fd < kMaxRtfsFiles) {
                g_rtfs_files[fd].open = false;
                g_rtfs_files[fd].cur_sector = 0;
            }
            LOGD("[RTFS] Close(fd=%u)", fd);
            break;
        }
        case 5u: {
            const uint32_t fd = mem::read32(c, call.send + 0u);
            const uint32_t num_sectors = mem::read32(c, call.send + 4u);
            const uint32_t ee_dst = mem::read32(c, call.send + 8u);
            if (fd < kMaxRtfsFiles && g_rtfs_files[fd].open && c.rt && c.rt->iso) {
                auto& f = g_rtfs_files[fd];
                const size_t total_bytes = static_cast<size_t>(num_sectors) * 2048u;
                if (uint8_t* dst = rdram_span(c, ee_dst, total_bytes)) {
                    const uint64_t byte_off = f.cur_sector * 2048u;
                    const size_t got = c.rt->iso->read_file_bytes(f.entry, byte_off, dst, total_bytes);
                    if (got < total_bytes) {
                        std::memset(dst + got, 0, total_bytes - got);
                    }
                    f.cur_sector += num_sectors;
                    LOGD("[RTFS] Read(fd=%u \"%s\", sec=%llu +%u, dst=0x%08x) -> %zu bytes",
                         fd, f.entry.path.c_str(), static_cast<unsigned long long>(byte_off / 2048u),
                         num_sectors, ee_dst, got);
                } else {
                    LOGW("[RTFS] Read invalid dst=0x%08x sectors=%u", ee_dst, num_sectors);
                }
            } else {
                LOGW("[RTFS] Read invalid fd=%u", fd);
            }
            signal_rtfs_complete(c, fd);
            break;
        }
        case 6u: {
            const uint32_t fd = mem::read32(c, call.send + 0u);
            const uint32_t sector = mem::read32(c, call.send + 4u);
            if (fd < kMaxRtfsFiles && g_rtfs_files[fd].open) {
                g_rtfs_files[fd].cur_sector = sector;
                LOGD("[RTFS] Seek(fd=%u, sector=%u)", fd, sector);
            }
            signal_rtfs_complete(c, fd);
            break;
        }
        case 7u: {
            break;
        }
        case 8u: {
            if (call.recv != 0 && call.recv_size >= 4u) {
                mem::write32(c, call.recv, 1u);
            }
            break;
        }
        case 13u: {
            for (auto& f : g_rtfs_files) f.open = false;
            break;
        }
        default: {
            LOGW("[RTFS] Unhandled RPC fno=%u send=0x%08x recv=0x%08x", call.fno, call.send, call.recv);
            if (call.recv != 0 && call.recv_size >= 4u) {
                mem::write32(c, call.recv, 1u);
            }
            break;
        }
    }
}

struct DbcSocket {
    bool active = false;
    uint32_t port = 0;
    uint32_t buf0 = 0;
    uint32_t buf1 = 0;
    uint32_t frame_cnt = 1;
};

constexpr uint32_t kMaxDbcSockets = 8u;
std::array<DbcSocket, kMaxDbcSockets> g_dbc_sockets{};

void write_ds2_pad2_buf(CpuContext& c, uint32_t buf_addr, uint32_t frame_cnt, const input::Pad& pad) {
    if (buf_addr == 0) return;
    uint8_t* dst = rdram_span(c, buf_addr, 128u);
    if (!dst) return;
    std::memset(dst, 0, 128u);
    dst[0] = 1u;
    dst[2] = 18u;
    dst[3] = 5u;
    const uint32_t valid = 1u;
    std::memcpy(dst + 4u, &valid, 4u);

    uint8_t* p = dst + 28u;
    p[0] = static_cast<uint8_t>(pad.buttons & 0xFFu);
    p[1] = static_cast<uint8_t>((pad.buttons >> 8) & 0xFFu);
    p[2] = pad.rx;
    p[3] = pad.ry;
    p[4] = pad.lx;
    p[5] = pad.ly;
    auto press = [&](uint16_t mask) -> uint8_t { return (pad.buttons & mask) == 0 ? 0xFFu : 0x00u; };
    p[6]  = press(input::ds2::kRight);
    p[7]  = press(input::ds2::kLeft);
    p[8]  = press(input::ds2::kUp);
    p[9]  = press(input::ds2::kDown);
    p[10] = press(input::ds2::kTriangle);
    p[11] = press(input::ds2::kCircle);
    p[12] = press(input::ds2::kCross);
    p[13] = press(input::ds2::kSquare);
    p[14] = press(input::ds2::kL1);
    p[15] = press(input::ds2::kR1);
    p[16] = press(input::ds2::kL2);
    p[17] = press(input::ds2::kR2);

    dst[46] = 0xFFu;
    dst[47] = 0xFFu;
    dst[48] = 0xFFu;
    dst[49] = 0xFFu;
    dst[50] = 0x00u;

    std::memcpy(dst + 124u, &frame_cnt, 4u);
}

void handle_dbc_rpc(CpuContext& c, const ps2::hle::RpcCall& call) {
    if (call.fno == 0x80001363u) {
        if (call.recv != 0 && call.recv_size >= 4u) {
            mem::write32(c, call.recv, 0x310u);
        }
        return;
    }
    if (call.fno == 0x80001301u) {
        const uint32_t port = mem::read32(c, call.send + 8u);
        const uint32_t slot = mem::read32(c, call.send + 12u);
        const uint32_t buf0 = mem::read32(c, call.send + 40u);
        const uint32_t buf1 = mem::read32(c, call.send + 44u);
        int32_t sock = -1;
        for (uint32_t i = 0; i < kMaxDbcSockets; ++i) {
            if (!g_dbc_sockets[i].active) {
                g_dbc_sockets[i] = {true, port, buf0, buf1, (port == 0) ? 2u : 0u};
                sock = static_cast<int32_t>(i);
                break;
            }
        }
        if (sock >= 0) {
            mem::write32(c, 0x00613240u + static_cast<uint32_t>(sock) * 4u, (port == 0) ? 1u : 0u);
            if (port == 0) {
                input::Pad neutral{};
                write_ds2_pad2_buf(c, buf0, 1u, neutral);
                write_ds2_pad2_buf(c, buf1, 2u, neutral);
            }
        }
        LOGI("[DBC-RPC] CreateSocket(port=%u, slot=%u, buf0=0x%08x, buf1=0x%08x) -> sock=%d",
             port, slot, buf0, buf1, sock);
        if (call.recv != 0 && call.recv_size >= 40u) {
            mem::write32(c, call.recv + 0u, 0u);
            mem::write32(c, call.recv + 4u, static_cast<uint32_t>(sock));
            mem::write32(c, call.recv + 36u, static_cast<uint32_t>(sock));
        }
        return;
    }
    if (call.fno == 0x80001302u) {
        const uint32_t sock = mem::read32(c, call.send + 0u);
        if (sock < kMaxDbcSockets) {
            g_dbc_sockets[sock].active = false;
            mem::write32(c, 0x00613240u + sock * 4u, 0u);
        }
        if (call.recv != 0 && call.recv_size >= 8u) {
            mem::write32(c, call.recv + 0u, 0u);
            mem::write32(c, call.recv + 4u, 1u);
        }
        return;
    }
    if (call.fno == 0x8000131Au) {
        const uint32_t sock = mem::read32(c, call.send + 0u);
        const uint32_t cmd  = mem::read32(c, call.send + 4u);
        if (call.recv != 0 && call.recv_size >= 144u) {
            const bool connected = (sock < kMaxDbcSockets && g_dbc_sockets[sock].active &&
                                    mem::read32(c, 0x00613240u + sock * 4u) != 0u);
            if (cmd == 0x0101800Cu) {
                mem::write32(c, call.recv + 8u, 1u);
                mem::write8(c, call.recv + 12u, connected ? 1u : 0u);
                mem::write32(c, call.recv + 140u, 0u);
            } else {
                LOGD("[DBC-RPC] Ctrl(sock=%u, cmd=0x%08x)", sock, cmd);
                mem::write32(c, call.recv + 8u, 0u);
                mem::write32(c, call.recv + 140u, 0u);
            }
        }
        return;
    }
    LOGD("[DBC-RPC] sid=0x%08x fno=0x%08x send=0x%08x(%u) recv=0x%08x(%u)",
         call.sid, call.fno, call.send, call.send_size, call.recv, call.recv_size);
    if (call.recv != 0 && call.recv_size >= 8u) {
        mem::write32(c, call.recv + 0u, 1u);
        mem::write32(c, call.recv + 4u, 1u);
    }
}

class MotoGP08GsExtension final : public ps2::gs::Extension {
public:
    bool WantsStreamHooks() const override { return false; }
    bool DepthTestedIs3D() const override { return true; }
    bool SeedsMaskedTargets() const override { return true; }

    void FrameEnd(ps2::hw::GsHwFrame& f) override {
        const size_t nb = f.batches.size();
        const size_t nv = f.vertices.size();
        if (nb == 0 || nv == 0) return;

        struct QuadBounds {
            float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
            float u0 = 1e9f, v0 = 1e9f, u1 = -1e9f, v1 = -1e9f;
        };
        auto bounds_of = [&](uint32_t start, uint32_t count) -> QuadBounds {
            QuadBounds q{};
            for (uint32_t k = 0; k < count && start + k < nv; ++k) {
                const auto& v = f.vertices[start + k];
                const float inv_q = (std::fabs(v.q) > 1e-7f) ? (1.0f / v.q) : 1.0f;
                const float uu = v.u * inv_q;
                const float vv = v.v * inv_q;
                q.x0 = std::min(q.x0, v.x); q.x1 = std::max(q.x1, v.x);
                q.y0 = std::min(q.y0, v.y); q.y1 = std::max(q.y1, v.y);
                q.u0 = std::min(q.u0, uu);  q.u1 = std::max(q.u1, uu);
                q.v0 = std::min(q.v0, vv);  q.v1 = std::max(q.v1, vv);
            }
            return q;
        };

        // Snap overtake pill left cap onto its body.
        struct BodyRef {
            uint32_t fbp = 0;
            size_t batch_idx = 0;
            float x0 = 0.0f, y0 = 0.0f, y1 = 0.0f;
        };
        std::vector<BodyRef> pill_bodies;
        for (size_t i = 0; i < nb; ++i) {
            const auto& b = f.batches[i];
            if (!b.tme || b.tex_w != 128u || b.tex_h != 256u || b.vertex_count < 12u) continue;
            if (b.first_vertex + 12u > nv) continue;
            const QuadBounds q = bounds_of(b.first_vertex, 12u);
            if (q.y0 >= 330.0f && q.y1 <= 448.0f &&
                q.u0 < 0.02f && q.u1 > 0.10f && q.u1 < 0.15f &&
                q.v0 > 0.43f && q.v0 < 0.46f && q.v1 > 0.54f && q.v1 < 0.58f) {
                pill_bodies.push_back({b.fbp, i, q.x0, q.y0, q.y1});
            }
        }

        if (!pill_bodies.empty()) {
            for (auto& body : pill_bodies) {
                const auto& b = f.batches[body.batch_idx];
                const uint32_t vbase = b.first_vertex;
                float sum_y0 = 0.0f, sum_y1 = 0.0f;
                int cnt_y0 = 0, cnt_y1 = 0;
                const float mid_y = 0.5f * (body.y0 + body.y1);
                for (uint32_t k = 0; k < 12u && vbase + k < nv; ++k) {
                    const float vy = f.vertices[vbase + k].y;
                    if (vy < mid_y) { sum_y0 += vy; ++cnt_y0; }
                    else            { sum_y1 += vy; ++cnt_y1; }
                }
                if (cnt_y0 > 0) body.y0 = std::round(sum_y0 / static_cast<float>(cnt_y0));
                if (cnt_y1 > 0) body.y1 = std::round(sum_y1 / static_cast<float>(cnt_y1));

                for (uint32_t off = 0; off + 12u <= b.vertex_count && vbase + off + 12u <= nv; off += 12u) {
                    const QuadBounds cq = bounds_of(vbase + off, 12u);
                    const bool is_black_right_cap = (cq.u0 > 0.50f && cq.v0 > 0.75f);
                    if (is_black_right_cap) continue;
                    const float cmid = 0.5f * (cq.y0 + cq.y1);
                    for (uint32_t k = 0; k < 12u; ++k) {
                        auto& v = f.vertices[vbase + off + k];
                        v.y = (v.y < cmid) ? body.y0 : body.y1;
                    }
                }
            }

            for (size_t i = 0; i < nb; ++i) {
                const auto& b = f.batches[i];
                if (!b.tme || b.tex_w != 128u || b.tex_h != 256u || (b.vertex_count % 6u) != 0u) continue;
                if (b.first_vertex + b.vertex_count > nv) continue;
                for (uint32_t off = 0; off < b.vertex_count; off += 6u) {
                    const uint32_t v0 = b.first_vertex + off;
                    const QuadBounds cap = bounds_of(v0, 6u);
                    if (cap.y0 < 330.0f || cap.y1 > 448.0f) continue;
                    if (!(cap.u0 < 0.02f && cap.u1 > 0.20f && cap.u1 < 0.26f &&
                          cap.v0 > 0.70f && cap.v0 < 0.73f && cap.v1 > 0.76f && cap.v1 < 0.79f)) {
                        continue;
                    }
                    const BodyRef* best = nullptr;
                    float best_err = 1e9f;
                    for (const auto& body : pill_bodies) {
                        if (body.fbp != b.fbp || body.batch_idx <= i) continue;
                        const float ex = std::fabs(cap.x1 - body.x0);
                        const float ey0 = std::fabs(cap.y0 - body.y0);
                        const float ey1 = std::fabs(cap.y1 - body.y1);
                        if (ex <= 3.0f && ey0 <= 3.0f && ey1 <= 3.0f) {
                            const float err = ex + ey0 + ey1;
                            if (err < best_err) {
                                best_err = err;
                                best = &body;
                            }
                        }
                    }
                    if (!best) continue;
                    const float dx = best->x0 - cap.x1;
                    for (uint32_t k = 0; k < 6u; ++k) {
                        auto& v = f.vertices[v0 + k];
                        v.x += dx;
                        const bool is_top = std::fabs(v.y - cap.y0) < std::fabs(v.y - cap.y1);
                        v.y = is_top ? best->y0 : best->y1;
                    }
                }
            }
        }

        // Hide HUD parts and box borders outside the 4:3 screen.
        const float aspect = app::OutputAspect();
        if (f.disp_w >= 512 && aspect > 4.0f / 3.0f + 0.01f) {
            size_t hud = nb;
            while (hud > 0 && !(f.batches[hud - 1u].zte && f.batches[hud - 1u].ztst >= 2u)) --hud;
            const float cx = static_cast<float>(f.disp_w) * 0.5f;
            const float half = cx * (4.0f / 3.0f) / aspect;
            std::vector<uint8_t> placed;
            if (hud > 0 && hud < nb) placed = PlaceRaceHud(f, hud, cx, half / cx);
            for (size_t i = 0; i < nb; ++i) {
                const auto& b = f.batches[i];
                const bool is_hud = hud > 0 && i >= hud;
                const bool is_flat = !b.tme && b.abe && b.ztst == 1u;
                if (b.tex_is_rt || (b.color_mask & 7u) != 7u || !(is_hud || is_flat)) continue;
                for (uint32_t off = 0; off + 3u <= b.vertex_count && b.first_vertex + off + 3u <= nv; off += 3u) {
                    if (!placed.empty() && placed[b.first_vertex + off]) continue;
                    auto* v = &f.vertices[b.first_vertex + off];
                    const float x0 = std::min({v[0].x, v[1].x, v[2].x});
                    const float x1 = std::max({v[0].x, v[1].x, v[2].x});
                    const bool outside = x1 <= cx - half || x0 >= cx + half;
                    const float h = std::max({v[0].y, v[1].y, v[2].y}) - std::min({v[0].y, v[1].y, v[2].y});
                    if (outside && (is_hud || (x1 - x0 < 2.0f && h > 300.0f))) v[1] = v[2] = v[0];
                }
            }
        }

        // Restore full-width 2x2 backdrop tiles.
        if (f.disp_w >= 512) {
            const float dw = static_cast<float>(f.disp_w);
            const float cx = dw * 0.5f;
            for (size_t i = 0; i + 3u < nb; ++i) {
                const auto& b0 = f.batches[i];
                const auto& b1 = f.batches[i + 1u];
                const auto& b2 = f.batches[i + 2u];
                const auto& b3 = f.batches[i + 3u];
                auto is_bg_tile = [&](const ps2::hw::GsHwBatch& b) -> bool {
                    return b.fbp == b0.fbp && b.tme && !b.tex_is_rt &&
                           b.tex_w == 256u && b.tex_h == 256u &&
                           b.vertex_count == 6u && (b.color_mask & 7u) == 7u &&
                           b.first_vertex + 6u <= nv;
                };
                if (!is_bg_tile(b0) || !is_bg_tile(b1) || !is_bg_tile(b2) || !is_bg_tile(b3)) continue;
                const QuadBounds q0 = bounds_of(b0.first_vertex, 6u);
                const QuadBounds q1 = bounds_of(b1.first_vertex, 6u);
                const QuadBounds q2 = bounds_of(b2.first_vertex, 6u);
                const QuadBounds q3 = bounds_of(b3.first_vertex, 6u);
                auto full_uv = [](const QuadBounds& q) {
                    return q.u0 <= 0.02f && q.u1 >= 0.98f && q.v0 <= 0.02f && q.v1 >= 0.98f;
                };
                if (!full_uv(q0) || !full_uv(q1) || !full_uv(q2) || !full_uv(q3)) continue;
                const float left_w = cx - q0.x0;
                const float right_w = q1.x1 - cx;
                if (q0.y0 >= -2.0f && q0.y0 <= 2.0f &&
                    q0.y1 >= 200.0f && q0.y1 <= 264.0f &&
                    std::fabs(q1.y0 - q0.y0) <= 2.0f && std::fabs(q1.y1 - q0.y1) <= 2.0f &&
                    std::fabs(q2.y0 - q0.y1) <= 2.0f && q2.y1 >= 440.0f &&
                    std::fabs(q3.y0 - q2.y0) <= 2.0f && std::fabs(q3.y1 - q2.y1) <= 2.0f &&
                    std::fabs(q0.x1 - cx) <= 2.0f && std::fabs(q1.x0 - cx) <= 2.0f &&
                    std::fabs(q2.x0 - q0.x0) <= 2.0f && std::fabs(q2.x1 - q0.x1) <= 2.0f &&
                    std::fabs(q3.x0 - q1.x0) <= 2.0f && std::fabs(q3.x1 - q1.x1) <= 2.0f &&
                    left_w > dw * 0.15f && left_w < dw * 0.49f &&
                    std::fabs(left_w - right_w) <= 2.0f) {
                    const float inv_k = cx / left_w;
                    for (size_t t = 0; t < 4u; ++t) {
                        const auto& bt = f.batches[i + t];
                        for (uint32_t k = 0; k < 6u; ++k) {
                            auto& v = f.vertices[bt.first_vertex + k];
                            v.x = cx + (v.x - cx) * inv_k;
                        }
                    }
                    i += 3u;
                }
            }
        }

        // Restore full-width rain overlay tiles, each half a screen wide.
        if (f.disp_w >= 512) {
            const float dw = static_cast<float>(f.disp_w);
            const float cx = dw * 0.5f;
            for (const auto& b : f.batches) {
                if (!b.tme || b.tex_is_rt || !b.fst || !b.abe || b.vertex_count != 6u || b.first_vertex + 6u > nv) continue;
                if ((b.color_mask & 7u) != 7u || b.scay1 - b.scay0 < 200) continue;
                const bool left = b.scax0 == 0 && std::fabs(static_cast<float>(b.scax1 + 1) - cx) <= 1.0f;
                const bool right = b.scax1 + 1 == f.disp_w && std::fabs(static_cast<float>(b.scax0) - cx) <= 1.0f;
                if (!left && !right) continue;
                const QuadBounds q = bounds_of(b.first_vertex, 6u);
                const float inner = left ? q.x1 : q.x0;
                const float width = q.x1 - q.x0;
                if (std::fabs(inner - cx) > 2.0f || width < dw * 0.15f || width > dw * 0.49f) continue;
                if (std::fabs(q.y0 - b.scay0) > 2.0f || std::fabs(q.y1 - (b.scay1 + 1)) > 2.0f) continue;
                for (uint32_t k = 0; k < 6u; ++k) {
                    auto& v = f.vertices[b.first_vertex + k];
                    v.x = cx + (v.x - cx) * (cx / width);
                }
            }
        }

        // Align top-left HUD cap onto its bar.
        for (size_t i = 0; i < nb; ++i) {
            const auto& b = f.batches[i];
            if (!b.tme || b.tex_w != 128u || b.tex_h != 256u || b.vertex_count != 12u) continue;
            if (b.first_vertex + 12u > nv) continue;
            const QuadBounds cap = bounds_of(b.first_vertex, 12u);
            if (cap.x0 < 10.0f || cap.x1 > 260.0f || cap.y0 < 10.0f || cap.y1 > 65.0f) continue;
            if (!(cap.u0 > 0.53f && cap.u1 < 0.75f && cap.v0 > 0.77f && cap.v1 < 0.87f)) continue;
            for (size_t j = (i > 4 ? i - 4 : 0); j < i; ++j) {
                const auto& mb = f.batches[j];
                if (mb.fbp != b.fbp || !mb.tme || mb.tex_w != 128u || mb.tex_h != 128u || mb.vertex_count != 12u) continue;
                if (mb.first_vertex + 12u > nv) continue;
                const QuadBounds mid = bounds_of(mb.first_vertex, 12u);
                if (std::fabs(mid.y0 - cap.y0) <= 1.5f && cap.x1 > mid.x0 + 0.15f && cap.x1 <= mid.x0 + 1.25f) {
                    const float cmid_y = 0.5f * (cap.y0 + cap.y1);
                    for (uint32_t k = 0; k < 12u; ++k) {
                        auto& v = f.vertices[b.first_vertex + k];
                        if (std::fabs(v.x - cap.x1) < 0.25f) v.x = mid.x0;
                        v.y = (v.y < cmid_y) ? mid.y0 : mid.y1;
                    }
                    break;
                }
            }
        }

        BatchLensDrops(f);
    }

private:
    // Race HUD goes to the screen edges. Rider names are projected with the widened camera, so only their size stays squeezed.
    static std::vector<uint8_t> PlaceRaceHud(ps2::hw::GsHwFrame& f, size_t hud, float cx, float k) {
        const size_t nb = f.batches.size();
        const size_t nv = f.vertices.size();
        const float shift = cx * (1.0f - k);
        struct Box {
            float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        };
        auto box_of = [&](uint32_t start, uint32_t count) {
            Box q{};
            for (uint32_t i = start; i < start + count; ++i) {
                const auto& v = f.vertices[i];
                const float x = cx + (v.x - cx) / k;
                q.x0 = std::min(q.x0, x); q.x1 = std::max(q.x1, x);
                q.y0 = std::min(q.y0, v.y); q.y1 = std::max(q.y1, v.y);
            }
            return q;
        };
        auto usable = [&](const ps2::hw::GsHwBatch& b) {
            return b.tme && !b.tex_is_rt && b.vertex_count > 0 &&
                   static_cast<size_t>(b.first_vertex) + b.vertex_count <= nv;
        };
        auto is_top_left = [](const Box& q) { return q.x1 <= 170.0f && q.y0 >= 5.0f && q.y1 <= 70.0f; };

        size_t speedo = nb, last_left = nb;
        for (size_t i = hud; i < nb; ++i) {
            const auto& b = f.batches[i];
            if (!usable(b)) continue;
            const Box q = box_of(b.first_vertex, std::min(b.vertex_count, 12u));
            if (b.tex_w == 256u && b.tex_h == 64u && std::fabs(q.x0 - 464.0f) <= 4.0f &&
                std::fabs(q.x1 - 626.0f) <= 4.0f && q.y0 >= 360.0f) {
                speedo = i;
            } else if (speedo < nb && is_top_left(q)) {
                last_left = i;
            } else if (last_left < nb) {
                break;
            }
        }
        if (speedo == nb || last_left == nb) return {};

        std::vector<uint8_t> placed(nv, 0);
        auto move = [&](uint32_t start, uint32_t count, float dx) {
            for (uint32_t i = start; i < start + count; ++i) {
                f.vertices[i].x += dx;
                placed[i] = 1;
            }
        };

        auto is_text = [](const ps2::hw::GsHwBatch& b) {
            return b.tme && b.tex_w == 256u && b.tex_h == 256u && b.wms == 0u && b.wmt == 0u;
        };
        auto is_row_piece = [](const Box& q) {
            return q.x1 <= 215.0f && q.y0 >= 55.0f && q.y1 <= 345.0f && q.y1 - q.y0 <= 110.0f;
        };
        std::vector<Box> rows;
        for (size_t i = hud; i < nb; ++i) {
            const auto& b = f.batches[i];
            if (b.tex_is_rt || is_text(b) || static_cast<size_t>(b.first_vertex) + b.vertex_count > nv) continue;
            if (i < speedo && !(b.tme && b.tex_w == 128u && (b.tex_h == 128u || b.tex_h == 256u))) continue;
            for (uint32_t off = 0; off + 3u <= b.vertex_count; off += 3u) {
                const Box q = box_of(b.first_vertex + off, 3u);
                if (!is_row_piece(q)) continue;
                move(b.first_vertex + off, 3u, -shift);
                auto row = std::find_if(rows.begin(), rows.end(), [&](const Box& r) {
                    return std::min(r.y1, q.y1) - std::max(r.y0, q.y0) >= 4.0f;
                });
                if (row == rows.end()) {
                    rows.push_back(q);
                } else {
                    row->x0 = std::min(row->x0, q.x0);
                    row->x1 = std::max(row->x1, q.x1);
                    row->y0 = std::min(row->y0, q.y0);
                    row->y1 = std::max(row->y1, q.y1);
                }
            }
        }
        // Session countdown: its pill can be drawn after the rest of the top left block.
        std::vector<uint32_t> timer;
        Box pill{};
        for (size_t i = hud; i < nb; ++i) {
            const auto& b = f.batches[i];
            if (b.tex_is_rt || is_text(b) || static_cast<size_t>(b.first_vertex) + b.vertex_count > nv) continue;
            for (uint32_t off = 0; off + 3u <= b.vertex_count; off += 3u) {
                const uint32_t v = b.first_vertex + off;
                const Box q = box_of(v, 3u);
                if (placed[v] || q.x0 < 20.0f || q.x1 > 135.0f || q.y0 < 9.0f || q.y1 > 38.0f) continue;
                timer.push_back(v);
                pill.x0 = std::min(pill.x0, q.x0); pill.x1 = std::max(pill.x1, q.x1);
                pill.y0 = std::min(pill.y0, q.y0); pill.y1 = std::max(pill.y1, q.y1);
            }
        }
        if (!timer.empty() && pill.x0 <= 30.0f && pill.x1 - pill.x0 >= 40.0f && pill.y1 - pill.y0 >= 15.0f) {
            for (const uint32_t v : timer) move(v, 3u, -shift);
            rows.push_back(pill);
        }
        auto in_row = [&](const Box& q) {
            const float mid = 0.5f * (q.y0 + q.y1);
            return std::any_of(rows.begin(), rows.end(), [&](const Box& r) {
                return q.x0 >= r.x0 - 4.0f && q.x1 <= r.x1 + 4.0f && mid >= r.y0 && mid <= r.y1;
            });
        };

        for (size_t i = hud; i < nb; ++i) {
            const auto& b = f.batches[i];
            if (!usable(b)) continue;
            const bool text = is_text(b);
            if (i >= last_left && text && b.vertex_count % 6u == 0u) {
                uint32_t start = b.first_vertex, count = 0;
                Box name{};
                auto flush = [&] {
                    if (count == 0) return;
                    const float mid = 0.5f * (name.x0 + name.x1);
                    if (in_row(name) || (i == last_left && is_top_left(name))) move(start, count, -shift);
                    else move(start, count, (mid - cx) * (1.0f - k));
                };
                for (uint32_t off = 0; off < b.vertex_count; off += 6u) {
                    const Box q = box_of(b.first_vertex + off, 6u);
                    const bool same = count > 0 && std::fabs((q.y0 + q.y1) - (name.y0 + name.y1)) <= 12.0f &&
                                      q.x0 <= name.x1 + 16.0f && q.x1 >= name.x0 - 16.0f;
                    if (!same) {
                        flush();
                        start = b.first_vertex + off;
                        count = 0;
                        name = q;
                    }
                    name.x0 = std::min(name.x0, q.x0); name.x1 = std::max(name.x1, q.x1);
                    name.y0 = std::min(name.y0, q.y0); name.y1 = std::max(name.y1, q.y1);
                    count += 6u;
                }
                flush();
                continue;
            }
            const bool arrows = b.tex_w == 128u && b.tex_h == 256u;
            if (i > last_left && !arrows) continue;
            for (uint32_t off = 0; off + 3u <= b.vertex_count; off += 3u) {
                const uint32_t v = b.first_vertex + off;
                if (placed[v]) continue;
                const Box q = box_of(v, 3u);
                const float mid = 0.5f * (q.x0 + q.x1);
                if (q.x0 >= 413.0f && (q.y1 <= 115.0f || q.y0 >= 345.0f)) move(v, 3u, shift);
                else if (i <= last_left && (is_top_left(q) || (text && in_row(q)) || (q.y0 >= 345.0f && mid <= cx + 4.0f))) move(v, 3u, -shift);
            }
        }
        return placed;
    }

    // Rain drops on the lens: do all screen copies first, then draw every drop.
    static void BatchLensDrops(ps2::hw::GsHwFrame& f) {
        using ps2::hw::GsHwBatch;
        constexpr uint32_t kAtlasFbp = 0x10000u;
        constexpr int kSlot = 32, kAtlasW = 512, kAtlasH = 256;
        constexpr int kCols = kAtlasW / kSlot, kMaxCells = kCols * (kAtlasH / kSlot);
        constexpr size_t kMinCopies = 4;

        const size_t nb = f.batches.size();
        const size_t nv = f.vertices.size();
        auto in_range = [&](const GsHwBatch& b) {
            return b.vertex_count > 0 && static_cast<size_t>(b.first_vertex) + b.vertex_count <= nv;
        };
        auto is_copy = [&](const GsHwBatch& b) {
            return b.fbw == 1u && b.tme && b.tex_is_rt && b.tex_tbp != b.fbp && b.fst &&
                   b.color_mask == 7u && !b.zwrite && !b.date && in_range(b);
        };
        auto is_drop = [&](const GsHwBatch& b, uint32_t src, uint32_t screen) {
            return b.fbp == screen && b.tme && b.tex_is_rt && b.tex_tbp == src && b.fst &&
                   b.tex_w == 64u && b.tex_h == 64u && b.wms == 2u && b.wmt == 2u && !b.zwrite && in_range(b);
        };

        size_t begin = 0;
        while (begin < nb && !(is_copy(f.batches[begin]) && begin + 1u < nb &&
                               is_drop(f.batches[begin + 1u], f.batches[begin].fbp, f.batches[begin].tex_tbp))) {
            ++begin;
        }
        if (begin >= nb) return;
        const uint32_t src = f.batches[begin].fbp;
        const uint32_t screen = f.batches[begin].tex_tbp;

        struct Move {
            size_t batch;
            int dx, dy;
        };
        std::vector<Move> copies, drops;
        int slot_cell[2] = {-1, -1};
        size_t end = begin;
        for (; end < nb; ++end) {
            const auto& b = f.batches[end];
            if (is_copy(b) && b.fbp == src && b.tex_tbp == screen) {
                if (static_cast<int>(copies.size()) >= kMaxCells) break;
                float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
                for (uint32_t k = 0; k < b.vertex_count; ++k) {
                    const auto& v = f.vertices[b.first_vertex + k];
                    x0 = std::min(x0, v.x); x1 = std::max(x1, v.x);
                    y0 = std::min(y0, v.y); y1 = std::max(y1, v.y);
                }
                const int slot = x0 < static_cast<float>(kSlot) ? 0 : 1;
                const float sx = static_cast<float>(slot * kSlot);
                if (x0 < sx || x1 > sx + kSlot || y0 < 0.0f || y1 > kSlot) return;
                const int cell = static_cast<int>(copies.size());
                slot_cell[slot] = cell;
                copies.push_back({end, (cell % kCols) * kSlot - slot * kSlot, (cell / kCols) * kSlot});
            } else if (is_drop(b, src, screen)) {
                float u0 = 1e9f, u1 = -1e9f;
                for (uint32_t k = 0; k < b.vertex_count; ++k) {
                    const float u = f.vertices[b.first_vertex + k].u;
                    u0 = std::min(u0, u); u1 = std::max(u1, u);
                }
                const int slot = 0.5f * (u0 + u1) < 0.5f ? 0 : 1;
                const int cell = slot_cell[slot];
                if (cell < 0) return;
                drops.push_back({end, (cell % kCols) * kSlot - slot * kSlot, (cell / kCols) * kSlot});
            } else {
                break;
            }
        }
        if (copies.size() < kMinCopies || drops.empty()) return;

        // The drop shape is the VRAM seed drawn just before the first copy.
        if (begin == 0) return;
        const GsHwBatch& shape = f.batches[begin - 1u];
        if (shape.fbp != src || !shape.tme || shape.tex_is_rt || shape.tex_key == 0 || shape.tex_w != 64u ||
            shape.tex_h != 64u) {
            return;
        }
        GsHwBatch seed{};
        seed.tme = 1;
        seed.tex_w = 64;
        seed.tex_h = 64;
        seed.tex_key = shape.tex_key;
        seed.fbp = kAtlasFbp;
        seed.fbw = kAtlasW / 64;
        seed.tfx = 1;
        seed.fst = 1;
        seed.zte = 0;
        seed.zwrite = 0;
        seed.abit = 2;
        seed.wms = 1;
        seed.wmt = 1;
        seed.scax1 = kAtlasW - 1;
        seed.scay1 = kAtlasH - 1;
        seed.first_vertex = static_cast<uint32_t>(nv);
        seed.vertex_count = static_cast<uint32_t>(copies.size() * 6u);
        f.vertices.ensure_extra(seed.vertex_count);
        auto* dst = f.vertices.data() + nv;
        for (size_t i = 0; i < copies.size(); ++i) {
            const int cx = (static_cast<int>(i) % kCols) * kSlot;
            const int cy = (static_cast<int>(i) / kCols) * kSlot;
            const float u = static_cast<float>(cx - copies[i].dx) / 64.0f;
            auto mk = [&](int ox, int oy) {
                return ps2::hw::GsHwVertex(static_cast<float>(cx + ox), static_cast<float>(cy + oy), 0.0f,
                                           u + static_cast<float>(ox) / 64.0f, static_cast<float>(oy) / 64.0f, 1.0f,
                                           0xFFFFFFFFu);
            };
            const auto tl = mk(0, 0), tr = mk(kSlot, 0), br = mk(kSlot, kSlot), bl = mk(0, kSlot);
            *dst++ = tl; *dst++ = tr; *dst++ = br;
            *dst++ = tl; *dst++ = br; *dst++ = bl;
        }
        f.vertices.set_size(nv + seed.vertex_count);

        std::vector<GsHwBatch> out;
        out.reserve(nb + 1u);
        out.insert(out.end(), f.batches.begin(), f.batches.begin() + static_cast<ptrdiff_t>(begin));
        out.push_back(seed);
        for (const Move& m : copies) {
            GsHwBatch b = f.batches[m.batch];
            for (uint32_t k = 0; k < b.vertex_count; ++k) {
                auto& v = f.vertices[b.first_vertex + k];
                v.x += static_cast<float>(m.dx);
                v.y += static_cast<float>(m.dy);
            }
            // Cs * FIX + Cs has no GPU blend, so brighten the vertex color instead.
            if (b.abe && b.a_sel == 0 && b.b_sel == 2 && b.c_sel == 2 && b.d_sel == 0) {
                for (uint32_t k = 0; k < b.vertex_count; ++k) {
                    auto& c = f.vertices[b.first_vertex + k].rgba;
                    uint32_t lit = c & 0xFF000000u;
                    for (uint32_t sh = 0; sh < 24u; sh += 8u) {
                        lit |= std::min(255u, ((c >> sh) & 0xFFu) * (128u + b.fix_alpha) / 128u) << sh;
                    }
                    c = lit;
                }
                b.abe = 0;
            }
            b.fbp = kAtlasFbp;
            b.fbw = kAtlasW / 64;
            b.scax0 = 0;
            b.scay0 = 0;
            b.scax1 = kAtlasW - 1;
            b.scay1 = kAtlasH - 1;
            out.push_back(b);
        }
        for (const Move& m : drops) {
            GsHwBatch b = f.batches[m.batch];
            for (uint32_t k = 0; k < b.vertex_count; ++k) {
                auto& v = f.vertices[b.first_vertex + k];
                v.u = (v.u * 64.0f + static_cast<float>(m.dx)) / static_cast<float>(kAtlasW);
                v.v = (v.v * 64.0f + static_cast<float>(m.dy)) / static_cast<float>(kAtlasH);
            }
            b.tex_tbp = kAtlasFbp;
            b.tex_w = kAtlasW;
            b.tex_h = kAtlasH;
            b.minu = static_cast<uint16_t>(std::max(0, b.minu + m.dx));
            b.maxu = static_cast<uint16_t>(b.maxu + m.dx);
            b.minv = static_cast<uint16_t>(b.minv + m.dy);
            b.maxv = static_cast<uint16_t>(b.maxv + m.dy);
            out.push_back(b);
        }
        out.insert(out.end(), f.batches.begin() + static_cast<ptrdiff_t>(end), f.batches.end());
        f.batches.swap(out);

        ps2::hw::GsHwTargetDesc td{};
        td.fbp = kAtlasFbp;
        td.fbw = kAtlasW / 64;
        td.gs_w = kAtlasW;
        td.gs_h = kAtlasH;
        f.targets.push_back(td);
    }
};

}

void OnPadTick(int port, input::Pad& pad) {
    app::menu::ApplyPad(port, pad);
    ps2::Runtime* rt = app::ActiveRuntime();
    if (!rt) return;

    for (uint32_t i = 0; i < kMaxDbcSockets; ++i) {
        auto& s = g_dbc_sockets[i];
        if (!s.active || s.port != static_cast<uint32_t>(port)) continue;
        const bool connected = (port == 0) || pad.connected;
        mem::write32(rt->cpu, 0x00613240u + i * 4u, connected ? 1u : 0u);
        if (connected) {
            const uint32_t fc = ++s.frame_cnt;
            const uint32_t dst = (fc & 1u) ? s.buf1 : s.buf0;
            write_ds2_pad2_buf(rt->cpu, dst, fc, pad);
        }
    }
}

bool IsBackgroundMovie() {
    return g_movie_is_bkg.load(std::memory_order_relaxed);
}

void OnGameLoaded() {
    g_sif_cmd_handlers.clear();
    g_movie_is_bkg.store(false, std::memory_order_relaxed);
    g_rwa_cb = 0;
    g_rwa_arg = 0;
    g_rwa_next_handle = 0x00190000u;
    g_rwa_logged_cmds.clear();
    g_rwa_suspended = false;
    g_rwa_silent_block_ready = false;
    g_rwa_voice_starts = 0;
    for (auto& v : g_rwa_voices) v = RwaVoiceShadow{};
    for (auto& s : g_rwa_streams) s = RwaStreamSlot{};
    for (auto& f : g_rtfs_files) f.open = false;
    for (auto& s : g_dbc_sockets) s.active = false;

    ps2::hle::register_rpc_handler(kRtfsRpcSid, &handle_rtfs_rpc);
    ps2::hle::register_rpc_handler(0x80001300u, &handle_dbc_rpc);
    ps2::hle::register_rpc_handler(0x8000131Cu, &handle_dbc_rpc);
    ps2::hle::register_rpc_handler(0x8000131Eu, &handle_dbc_rpc);
    ps2::hle::register_rpc_handler(0x8000131Fu, &handle_dbc_rpc);
    ps2::gs::SetExtension(std::make_unique<MotoGP08GsExtension>());
    LOGI("[MotoGP08] Registered RTFS + DBC/libpad2 SIF RPC handlers");
}

}

EE_FUNC(sub_00109C68) {
    const uint32_t cmd_id = ctx.gpr[4].u32[0];
    const uint32_t handler = ctx.gpr[5].u32[0];
    const uint32_t harg = ctx.gpr[6].u32[0];
    motogp::g_sif_cmd_handlers[cmd_id] = {handler, harg};
    LOGD("[MotoGP08] sceSifAddCmdHandler(cmd=%u, fn=0x%08x, arg=0x%08x)", cmd_id, handler, harg);
    __imp__sub_00109C68(ctx);
}

EE_FUNC(sub_00137368) {
    const uint32_t cb = ctx.gpr[4].u32[0];
    const uint32_t arg = ctx.gpr[5].u32[0];
    const uint32_t max_cmd = ctx.gpr[6].u32[0];
    motogp::g_rwa_cb = cb;
    motogp::g_rwa_arg = arg;
    const uint32_t gp = ctx.gpr[28].u32[0];
    ps2::mem::write32(ctx, gp - 32616u, cb);
    ps2::mem::write32(ctx, gp - 32608u, arg);
    LOGI("[RWA-HLE] rwaCommsInit(cb=0x%08x, arg=0x%08x, max_cmd=%u) -> 1", cb, arg, max_cmd);
    ctx.gpr[2].s64[0] = 1;
}

EE_FUNC(sub_00137718) {
    const uint32_t a0  = ctx.gpr[4].u32[0];
    const uint32_t a1  = ctx.gpr[5].u32[0];
    const uint32_t a2  = ctx.gpr[6].u32[0];
    const uint32_t cmd = ctx.gpr[7].u32[0];
    const uint32_t t0  = ctx.gpr[8].u32[0];
    const uint32_t t1  = ctx.gpr[9].u32[0];
    const uint32_t t2  = ctx.gpr[10].u32[0];
    const uint32_t t3  = ctx.gpr[11].u32[0];

    if (motogp::g_rwa_logged_cmds.insert(cmd).second) {
        LOGI("[RWA-HLE] cmd=%u a0=0x%08x a1=0x%08x a2=0x%08x t0=0x%08x t1=0x%08x t2=0x%08x t3=0x%08x",
             cmd, a0, a1, a2, t0, t1, t2, t3);
    }

    switch (cmd) {
        case 7u:
            if (ctx.rt && ctx.rt->spu2 && a2 > 0) {
                if (const uint8_t* src = motogp::rdram_span(ctx, a1, a2)) {
                    ctx.rt->spu2->write_ram(a0, src, a2);
                }
            }
            break;
        case 17u:
            motogp::call_guest_fn(ctx, motogp::g_rwa_cb, motogp::g_rwa_arg, 26u, 0u, 0u, 0u);
            break;
        case 18u:
            if (ctx.rt && ctx.rt->spu2) ctx.rt->spu2->key_off_all();
            if (ctx.rt && ctx.rt->audio) {
                for (auto& st : motogp::g_rwa_streams) {
                    if (st.in_use) ctx.rt->audio->stop_voice(st.audio_voice_id);
                    st = motogp::RwaStreamSlot{};
                }
            }
            motogp::call_guest_fn(ctx, motogp::g_rwa_cb, motogp::g_rwa_arg, 18u, 0u, 0u, 0u);
            break;
        case 19u:
            motogp::call_guest_fn(ctx, motogp::g_rwa_cb, motogp::g_rwa_arg, 27u, 0x00100000u, 0x00100000u, 0u);
            break;
        case 21u:
            motogp::call_guest_fn(ctx, motogp::g_rwa_cb, motogp::g_rwa_arg, 28u, 0x00180000u, 0u, 0u);
            break;
        case 20u:
            motogp::rwa_sync_voices(ctx, a1);
            motogp::rwa_streams_tick(ctx);
            if (motogp::g_rwa_arg != 0) {
                ps2::mem::write32(ctx, motogp::g_rwa_arg + 4976u, t2);
            }
            break;
        case 50u: {
            uint32_t handle = 0;
            for (uint32_t i = 0; i < motogp::kMaxRwaStreams; ++i) {
                auto& st = motogp::g_rwa_streams[i];
                if (!st.in_use) {
                    st = motogp::RwaStreamSlot{};
                    st.in_use = true;
                    st.handle = 0x00190100u + i * 0x40u;
                    st.ee_status_buf = t3;
                    st.ee_stream = (t3 >= 8064u) ? (t3 - 8064u) : 0u;
                    st.iop_buf = 0x001A0000u + i * 0x1000u;
                    st.audio_voice_id = 0x52575300u + i;
                    st.last_ack_seq = (st.ee_stream != 0) ? ps2::mem::read32(ctx, st.ee_stream + 3800u) : 0u;
                    handle = st.handle;
                    LOGI("[RWA-STREAM] Created stream slot=%u handle=0x%08x ee_stream=0x%08x status=0x%08x",
                         i, st.handle, st.ee_stream, st.ee_status_buf);
                    break;
                }
            }
            if (handle == 0) handle = (motogp::g_rwa_next_handle += 0x40u);
            motogp::call_guest_fn(ctx, motogp::g_rwa_cb, motogp::g_rwa_arg, 51u, t2, handle, t1);
            break;
        }
        case 52u: {
            for (auto& st : motogp::g_rwa_streams) {
                if (st.in_use && st.handle == t3) {
                    if (ctx.rt && ctx.rt->audio) ctx.rt->audio->stop_voice(st.audio_voice_id);
                    LOGI("[RWA-STREAM] Destroyed stream handle=0x%08x", t3);
                    st = motogp::RwaStreamSlot{};
                    break;
                }
            }
            motogp::call_guest_fn(ctx, motogp::g_rwa_cb, motogp::g_rwa_arg, 53u, t2, 1u, t1);
            break;
        }
        case 54u: {
            uint32_t iop_buf = (motogp::g_rwa_next_handle += 0x1000u);
            for (const auto& st : motogp::g_rwa_streams) {
                if (st.in_use && st.handle == t3) {
                    iop_buf = st.iop_buf;
                    break;
                }
            }
            motogp::call_guest_fn(ctx, motogp::g_rwa_cb, motogp::g_rwa_arg, 55u, t2, iop_buf, t1);
            break;
        }
        case 60u: {
            if (a1 != 0) {
                const uint32_t shandle = ps2::mem::read32(ctx, a1 + 0u);
                const uint32_t op = ps2::mem::read32(ctx, a1 + 4u);
                motogp::RwaStreamSlot* slot = nullptr;
                for (auto& st : motogp::g_rwa_streams) {
                    if (st.in_use && st.handle == shandle) { slot = &st; break; }
                }
                if (op == 1u) {
                    ps2::mem::write32(ctx, a1 + 8u, (slot && slot->file_open) ? 1u : 0u);
                } else if (op == 2u) {
                    const bool ok = (slot && slot->file_open);
                    ps2::mem::write32(ctx, a1 + 136u, ok ? 1u : 0u);
                    ps2::mem::write32(ctx, a1 + 140u, 0u);
                    ps2::mem::write32(ctx, a1 + 144u, ok ? slot->total_samples : 0u);
                    ps2::mem::write32(ctx, a1 + 148u, ok ? slot->sample_rate : 44094u);
                } else if (op == 3u) {
                    ps2::mem::write32(ctx, a1 + 12u, (slot && slot->file_open) ? 1u : 0u);
                }
            }
            motogp::call_guest_fn(ctx, motogp::g_rwa_cb, motogp::g_rwa_arg, 61u, t2, 1u, t1);
            break;
        }
        case 68u: {
            motogp::call_guest_fn(ctx, motogp::g_rwa_cb, motogp::g_rwa_arg, 69u, t2, 1u, t1);
            break;
        }
        case 70u: {
            motogp::call_guest_fn(ctx, motogp::g_rwa_cb, motogp::g_rwa_arg, 71u, t2, 1u, t1);
            break;
        }
        case 42u:
        case 44u:
        case 48u:
        case 56u:
        case 58u:
        case 64u:
        case 66u: {
            const uint32_t res_val = (cmd == 42u) ? 1u : (motogp::g_rwa_next_handle += 0x40u);
            motogp::call_guest_fn(ctx, motogp::g_rwa_cb, motogp::g_rwa_arg, cmd + 1u, t2, res_val, t1);
            break;
        }
        default:
            break;
    }

    ctx.gpr[2].s64[0] = 1;
}

// Skip frame timer VBlank busy-wait.
EE_FUNC(sub_0038EC10) {
    const uint32_t obj = ctx.gpr[4].u32[0];
    const int32_t start = static_cast<int32_t>(ps2::mem::read32(ctx, obj + 12u));

    for (;;) {
        const uint32_t clk_obj = ps2::mem::read32(ctx, obj + 20u);
        const int32_t cur = static_cast<int32_t>(ps2::mem::read32(ctx, clk_obj + 52u));
        ps2::mem::write32(ctx, obj + 12u, static_cast<uint32_t>(cur));
        const int32_t delta = static_cast<int32_t>(static_cast<uint32_t>(cur) - static_cast<uint32_t>(start));
        const int32_t target = static_cast<int32_t>(ps2::mem::read32(ctx, obj + 56u)) *
                               static_cast<int32_t>(ps2::mem::read32(ctx, obj + 68u));
        if (delta >= target) {
            if (ps2::mem::read8(ctx, obj + 44u) != 0u) {
                ctx.fpr[0] = 0u;
                ps2::mem::write8(ctx, obj + 44u, 0u);
                ps2::kernel::poll_irqs(ctx, 0x0038ECDCu);
                return;
            }
            const float f_delta = static_cast<float>(static_cast<uint32_t>(delta));
            float scale = 0.0f;
            const uint32_t scale_bits = ps2::mem::read32(ctx, obj + 32u);
            std::memcpy(&scale, &scale_bits, sizeof(scale));
            float dt = f_delta * scale;
            if (dt > 1.0f) dt = 1.0f;
            float min_dt = 0.0f;
            constexpr uint32_t kMinDtBits = 0x3A83126Fu;
            std::memcpy(&min_dt, &kMinDtBits, sizeof(min_dt));
            if (dt <= min_dt) dt = min_dt;
            uint32_t out_bits = 0;
            std::memcpy(&out_bits, &dt, sizeof(out_bits));
            ctx.fpr[0] = out_bits;
            return;
        }
        if (!ctx.rt) {
            ctx.fpr[0] = 0u;
            return;
        }
        if (auto* sched = ctx.rt->scheduler.get()) {
            const uint64_t now = ctx.rt->virtual_cycles;
            const uint64_t next_ev = sched->next_event_cycle();
            const uint64_t step = (next_ev > now) ? (next_ev - now) : 512ull;
            ctx.pc = 0x0038EC4Cu;
            ctx.cycle_budget = 4096;
            sched->advance_cycles(ctx, step);
            if (ctx.load_irq_pending() != 0) {
                sched->check_and_deliver_irqs(ctx);
            }
        } else {
            ps2::kernel::poll_irqs(ctx, 0x0038EC4Cu);
        }
    }
}

// Skip display-list flip busy-wait when idle.
EE_FUNC(sub_00169B60) {
    const ps2::R128 saved_s0 = ctx.gpr[16];
    const ps2::R128 saved_s1 = ctx.gpr[17];
    const uint64_t saved_ra = ctx.gpr[31].u64[0];
    const uint32_t gp = ctx.gpr[28].u32[0];

    auto call_direct = [&](uint32_t target, uint32_t ret_pc) {
        ctx.gpr[31].s64[0] = ps2::ops::sext32(ret_pc);
        if (ctx.rt) {
            if (ps2::RecompFn fn = ctx.rt->lookup_fn(target)) {
                fn(ctx);
                return;
            }
        }
        ps2::call_indirect(ctx, ret_pc - 8u, target);
    };

    call_direct(0x00169800u, 0x00169B74u);

    if (ps2::mem::read32(ctx, gp - 24116u) != 0u) {
        if ((ps2::mem::read32(ctx, 0x1000D000u) & 256u) != 0u) {
            ps2::mem::write32(ctx, 0x1000E020u, 256u);
            while (!ps2::mem::read_cpcond0(ctx)) {
                if (!ctx.rt) break;
                ps2::kernel::poll_irqs(ctx, 0x00169BB8u);
            }
        }
        const uint32_t v24112 = ps2::mem::read32(ctx, gp - 24112u);
        if (v24112 != 0u) {
            uint32_t p = ps2::mem::read32(ctx, gp - 24120u);
            ps2::mem::write32(ctx, p, 4385u);
            ps2::mem::write32(ctx, p + 4u, ps2::mem::read32(ctx, gp - 24108u));
            ps2::mem::write32(ctx, gp - 24120u, p + 8u);
            ps2::mem::write32(ctx, p + 8u, 290u);
            ps2::mem::write32(ctx, p + 12u, v24112);
        } else {
            const uint32_t p = ps2::mem::read32(ctx, gp - 24120u);
            ps2::mem::write32(ctx, p, ps2::mem::read32(ctx, gp - 24116u));
            ps2::mem::write32(ctx, p + 4u, ps2::mem::read32(ctx, gp - 24108u));
        }
        ps2::mem::write32(ctx, gp - 24108u, 0u);
        ps2::mem::write32(ctx, gp - 24112u, 0u);
        ps2::mem::write32(ctx, gp - 24116u, 0u);
        ps2::mem::write32(ctx, gp - 24120u, 0u);
    }

    const uint32_t s0 = ps2::mem::read32(ctx, gp - 24156u) - ps2::mem::read32(ctx, gp - 24160u);
    for (;;) {
        bool waiting = (ps2::mem::read32(ctx, gp - 24208u) != ps2::mem::read32(ctx, gp - 24212u));
        if (!waiting) {
            waiting = (ps2::mem::read8(ctx, gp - 24192u) != 0u);
        }
        const uint32_t cb = ps2::mem::read32(ctx, gp - 24284u);
        if (cb != 0u) {
            ctx.gpr[4].u64[0] = waiting ? 1ull : 0ull;
            ctx.gpr[5].s64[0] = ps2::ops::sext32(s0);
            ctx.gpr[31].s64[0] = ps2::ops::sext32(0x00169C70u);
            ps2::call_indirect(ctx, 0x00169C68u, cb);
        }
        if (!waiting) break;
        if (!ctx.rt) break;
        if (cb == 0u && ctx.rt->scheduler) {
            auto* sched = ctx.rt->scheduler.get();
            const uint64_t now = ctx.rt->virtual_cycles;
            const uint64_t next_ev = sched->next_event_cycle();
            const uint64_t step = (next_ev > now) ? (next_ev - now) : 512ull;
            ctx.pc = 0x00169C70u;
            ctx.cycle_budget = 4096;
            sched->advance_cycles(ctx, step);
            if (ctx.load_irq_pending() != 0) {
                sched->check_and_deliver_irqs(ctx);
            }
        } else {
            ps2::kernel::poll_irqs(ctx, 0x00169C70u);
        }
    }

    ctx.irq_enabled = 0u;
    ctx.cop0[12] &= ~0x10000u;
    const uint8_t idx = ps2::mem::read8(ctx, gp - 24144u);
    const uint32_t buf_tbl = gp - 24136u;
    ps2::mem::write32(ctx, gp - 24212u, ps2::mem::read32(ctx, gp - 24168u));
    ps2::mem::write32(ctx, gp - 24208u, ps2::mem::read32(ctx, buf_tbl + static_cast<uint32_t>(idx) * 4u));
    ctx.irq_enabled = 1u;
    ctx.cop0[12] |= 0x10000u;

    const uint8_t next_idx = static_cast<uint8_t>(idx ^ 1u);
    ps2::mem::write8(ctx, gp - 24144u, next_idx);
    const uint32_t buf_sz = ps2::mem::read32(ctx, gp - 24140u);
    ps2::mem::write32(ctx, gp - 24124u, 0u);
    ps2::mem::write32(ctx, gp - 24128u, 0u);
    const uint32_t base = ps2::mem::read32(ctx, buf_tbl + static_cast<uint32_t>(next_idx) * 4u);
    const uint32_t ptr128 = base + 128u;
    const uint32_t end_ptr = base + buf_sz;
    ps2::mem::write32(ctx, gp - 24160u, ptr128);
    ps2::mem::write32(ctx, gp - 24168u, base);
    ps2::mem::write32(ctx, gp - 24156u, end_ptr);
    ps2::mem::write32(ctx, gp - 24164u, ptr128 - 8u);
    ps2::mem::write32(ctx, gp - 24148u, end_ptr);

    ctx.gpr[4].s64[0] = ps2::ops::sext32(base);
    ctx.gpr[5].s64[0] = ps2::ops::sext32(end_ptr - 1u);
    call_direct(0x00107558u, 0x00169D08u);

    ctx.irq_enabled = 0u;
    ctx.cop0[12] &= ~0x10000u;
    ctx.gpr[4].s64[0] = -1;
    call_direct(0x00168F70u, 0x00169D30u);
    ctx.irq_enabled = 1u;
    ctx.cop0[12] |= 0x10000u;

    ctx.gpr[16] = saved_s0;
    ctx.gpr[17] = saved_s1;
    ctx.gpr[31].u64[0] = saved_ra;
}

namespace {

constexpr uint32_t kRwParallel = 2u;

float WindowWiden(ps2::CpuContext& ctx, uint32_t cam) {
    constexpr float kBaseAspect = 4.0f / 3.0f;
    const uint32_t fb_raster = ps2::mem::read32(ctx, cam + 96u);
    if (fb_raster == 0u || ps2::mem::read32(ctx, cam + 20u) == kRwParallel) return 1.0f;
    const int32_t fb_w = static_cast<int32_t>(ps2::mem::read32(ctx, fb_raster + 12u));
    const int32_t fb_h = static_cast<int32_t>(ps2::mem::read32(ctx, fb_raster + 16u));
    if (fb_w < 512 || fb_h < 200) return 1.0f;
    const float aspect = app::OutputAspect();
    return aspect > kBaseAspect + 0.01f ? aspect / kBaseAspect : 1.0f;
}

// These callers pass a window read back from a camera.
bool IsWindowReadBack(uint32_t ra) {
    return ra == 0x0020F4D4u || ra == 0x0027D7C8u || ra == 0x0027DA18u || ra == 0x00280A08u;
}

}

// Parallel (HUD) cameras keep the 4:3 window.
EE_FUNC(sub_0015F030) {
    const uint32_t cam = ctx.gpr[4].u32[0];
    if (cam != 0u && ctx.gpr[5].u32[0] == kRwParallel) {
        const float widen = WindowWiden(ctx, cam);
        if (widen > 1.0f) {
            float vx = 0.0f;
            const uint32_t wide_bits = ps2::mem::read32(ctx, cam + 104u);
            std::memcpy(&vx, &wide_bits, sizeof(float));
            vx /= widen;
            const float inv_vx = (vx != 0.0f) ? (1.0f / vx) : 0.0f;
            uint32_t vx_bits = 0u, ivx_bits = 0u;
            std::memcpy(&vx_bits, &vx, sizeof(float));
            std::memcpy(&ivx_bits, &inv_vx, sizeof(float));
            ps2::mem::write32(ctx, cam + 104u, vx_bits);
            ps2::mem::write32(ctx, cam + 112u, ivx_bits);
        }
    }
    __imp__sub_0015F030(ctx);
}

// Spread lens rain drops to the screen edges instead of the TV safe area.
EE_FUNC(sub_0029BC10) {
    const uint32_t drop = ctx.gpr[6].u32[0];
    const int32_t h = static_cast<int32_t>(ps2::mem::read32(ctx, ctx.gpr[28].u32[0] - 26076u));
    if (drop == 0u || h < 200) {
        __imp__sub_0029BC10(ctx);
        return;
    }
    const uint32_t x = ps2::mem::read32(ctx, drop);
    const uint32_t y = ps2::mem::read32(ctx, drop + 4u);
    const int32_t wide_x = std::max(0, (static_cast<int32_t>(x) - 32) * 616 / 576);
    const int32_t wide_y = std::max(0, (static_cast<int32_t>(y) - 32) * (h - 16) / (h - 64));
    ps2::mem::write32(ctx, drop, static_cast<uint32_t>(wide_x));
    ps2::mem::write32(ctx, drop + 4u, static_cast<uint32_t>(wide_y));
    __imp__sub_0029BC10(ctx);
    ps2::mem::write32(ctx, drop, x);
    ps2::mem::write32(ctx, drop + 4u, y);
}

// Widen 3D camera horizontal view window for Hor+ widescreen.
EE_FUNC(sub_0015F0C0) {
    const uint64_t cam_u64 = ctx.gpr[4].u64[0];
    const uint32_t cam = ctx.gpr[4].u32[0];
    const uint32_t vw_ptr = ctx.gpr[5].u32[0];
    if (cam == 0u || vw_ptr == 0u) {
        ctx.gpr[2].u64[0] = cam_u64;
        return;
    }

    const uint32_t vx_bits = ps2::mem::read32(ctx, vw_ptr + 0u);
    const uint32_t vy_bits = ps2::mem::read32(ctx, vw_ptr + 4u);
    float vx = 0.0f, vy = 0.0f;
    std::memcpy(&vx, &vx_bits, sizeof(float));
    std::memcpy(&vy, &vy_bits, sizeof(float));

    const uint32_t ra = ctx.gpr[31].u32[0];
    const float widen = IsWindowReadBack(ra) ? 1.0f : WindowWiden(ctx, cam);
    vx *= widen;

    const float inv_vx = (vx != 0.0f) ? (1.0f / vx) : 0.0f;
    const float inv_vy = (vy != 0.0f) ? (1.0f / vy) : 0.0f;
    uint32_t out_vx = 0u, out_vy = 0u, out_ivx = 0u, out_ivy = 0u;
    std::memcpy(&out_vx, &vx, sizeof(float));
    std::memcpy(&out_vy, &vy, sizeof(float));
    std::memcpy(&out_ivx, &inv_vx, sizeof(float));
    std::memcpy(&out_ivy, &inv_vy, sizeof(float));

    ps2::mem::write32(ctx, cam + 104u, out_vx);
    ps2::mem::write32(ctx, cam + 108u, out_vy);
    ps2::mem::write32(ctx, cam + 112u, out_ivx);
    ps2::mem::write32(ctx, cam + 116u, out_ivy);

    const uint32_t parent_frame = ps2::mem::read32(ctx, cam + 4u);
    if (parent_frame != 0u) {
        const uint64_t saved_ra = ctx.gpr[31].u64[0];
        ctx.gpr[4].s64[0] = ps2::ops::sext32(parent_frame);
        ctx.gpr[31].s64[0] = ps2::ops::sext32(0x0015F118u);
        if (ctx.rt) {
            if (ps2::RecompFn fn = ctx.rt->lookup_fn(0x00160370u)) {
                fn(ctx);
            } else {
                ps2::call_indirect(ctx, 0x0015F110u, 0x00160370u);
            }
        }
        ctx.gpr[31].u64[0] = saved_ra;
    }

    ctx.gpr[2].u64[0] = cam_u64;
}
