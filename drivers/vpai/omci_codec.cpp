#include "omci_codec.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace vpai::omci {
namespace {

constexpr std::size_t kGetValues = 25;     // Get response: octets 4..28 of the contents
constexpr std::size_t kSetValues = 30;     // Set request / AVC: octets 3..32
constexpr std::size_t kUploadValues = 26;  // MIB upload next response: octets 7..32

std::uint16_t be16(const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] << 8 | p[1]); }

void put16(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v >> 8);
    p[1] = static_cast<std::uint8_t>(v);
}

std::uint16_t bit(std::uint8_t index) { return static_cast<std::uint16_t>(1u << (16 - index)); }

std::uint64_t as_uint(const json& v) {
    if (v.is_number_unsigned()) return v.get<std::uint64_t>();
    if (v.is_number_integer()) return static_cast<std::uint64_t>(v.get<std::int64_t>());
    if (v.is_number_float()) return static_cast<std::uint64_t>(v.get<double>());
    if (v.is_boolean()) return v.get<bool>() ? 1 : 0;
    return 0;
}

std::vector<std::uint8_t> as_bytes(const json& v) {
    std::vector<std::uint8_t> out;
    if (v.is_array()) {
        for (const auto& b : v) out.push_back(static_cast<std::uint8_t>(as_uint(b)));
    } else if (v.is_string()) {
        const auto& s = v.get_ref<const std::string&>();
        const bool hex = s.size() % 2 == 0 && std::all_of(s.begin(), s.end(), [](unsigned char c) {
                             return std::isxdigit(c) != 0;
                         });
        if (hex) {
            for (std::size_t i = 0; i < s.size(); i += 2)
                out.push_back(static_cast<std::uint8_t>(std::stoi(s.substr(i, 2), nullptr, 16)));
        } else {
            out.assign(s.begin(), s.end());
        }
    }
    return out;
}

// Writes one attribute value; `out` has a.length octets.
void put_value(const AttrDef& a, const json& v, std::uint8_t* out) {
    std::memset(out, 0, a.length);
    switch (a.kind) {
    case Kind::Uint: {
        const auto n = as_uint(v);
        for (std::size_t i = 0; i < a.length; ++i) out[i] = static_cast<std::uint8_t>(n >> (8 * (a.length - 1 - i)));
        break;
    }
    case Kind::String:
        if (v.is_string()) {
            const auto& s = v.get_ref<const std::string&>();
            std::memcpy(out, s.data(), std::min<std::size_t>(s.size(), a.length));
        }
        break;
    case Kind::Bytes: {
        const auto b = as_bytes(v);
        std::memcpy(out, b.data(), std::min<std::size_t>(b.size(), a.length));
        break;
    }
    case Kind::Table:
        break;
    }
}

json get_value(const AttrDef& a, const std::uint8_t* in) {
    switch (a.kind) {
    case Kind::Uint: {
        std::uint64_t n = 0;
        for (std::size_t i = 0; i < a.length; ++i) n = n << 8 | in[i];
        return n;
    }
    case Kind::String:
        return std::string(reinterpret_cast<const char*>(in), strnlen(reinterpret_cast<const char*>(in), a.length));
    case Kind::Table:  // one row, as written by a Set
    case Kind::Bytes: {
        static const char* digits = "0123456789abcdef";
        std::string s;
        for (std::size_t i = 0; i < a.length; ++i) {
            s += digits[in[i] >> 4];
            s += digits[in[i] & 15];
        }
        return s;
    }
    }
    return nullptr;
}

const json& attr_value(const json& attrs, const char* name) {
    static const json none;
    if (!attrs.is_object()) return none;
    auto it = attrs.find(name);
    return it == attrs.end() ? none : *it;
}

// Packs the attributes of `attrs` present in `mask` (or all, if mask is
// nullopt) into `out`, in index order, until `room` octets are used. Returns
// the mask of the attributes written; `skipped` gets the ones that did not
// fit or cannot be carried (tables, unknown).
std::uint16_t pack(const MeDef* me, const json& attrs, std::optional<std::uint16_t> mask, std::uint8_t* out,
                   std::size_t room, std::uint16_t* skipped = nullptr) {
    std::uint16_t written = 0, failed = 0;
    std::size_t used = 0;
    for (std::uint8_t idx = 1; idx <= 16; ++idx) {
        if (mask && !(*mask & bit(idx))) continue;
        const AttrDef* a = me ? me->attr(idx) : nullptr;
        if (!mask && (!a || !attrs.is_object() || !attrs.contains(a->name))) continue;
        if (!a || a->kind == Kind::Table || used + a->length > room) {
            failed |= bit(idx);
            continue;
        }
        put_value(*a, attr_value(attrs, a->name), out + used);
        used += a->length;
        written |= bit(idx);
    }
    if (skipped) *skipped = failed;
    return written;
}

}  // namespace

std::optional<Request> decode_request(const std::uint8_t* data, std::size_t len, DecodeError* err) {
    const auto fail = [&](DecodeError e) -> std::optional<Request> {
        if (err) *err = e;
        return std::nullopt;
    };
    if (!data || len < kHeaderLen) return fail(DecodeError::Length);
    if (data[3] == kExtendedDevice) return fail(DecodeError::Device);
    if (data[3] != kBaselineDevice) return fail(DecodeError::Format);
    if (len != kMessageLen && len != kWireLen && len != kWireLen + 4) return fail(DecodeError::Length);

    Request r;
    r.tci = be16(data);
    r.op = data[2] & 0x1F;
    r.cls = be16(data + 4);
    r.instance = be16(data + 6);
    const std::uint8_t* c = data + kHeaderLen;
    r.envelope = {{"tci", r.tci}, {"op", r.op}, {"device_id", kBaselineDevice}, {"class", r.cls},
                  {"instance", r.instance}};
    const MeDef* me = find_me(r.cls);
    switch (r.op) {
    case kCreate: {
        if (!me) break;
        json attrs = json::object();
        std::uint16_t mask = 0;
        std::size_t used = 0;
        for (const auto& a : me->attrs) {
            if (!(a.flags & kSbc) || a.kind == Kind::Table) continue;
            if (used + a.length > kContentsLen) return fail(DecodeError::Format);
            attrs[a.name] = get_value(a, c + used);
            used += a.length;
            mask |= bit(a.index);
        }
        r.envelope["attr_mask"] = mask;
        r.envelope["attrs"] = std::move(attrs);
        break;
    }
    case kSet: {
        const std::uint16_t mask = be16(c);
        r.envelope["attr_mask"] = mask;
        if (!me) break;
        json attrs = json::object();
        std::size_t used = 2;
        for (std::uint8_t idx = 1; idx <= 16; ++idx) {
            if (!(mask & bit(idx))) continue;
            const AttrDef* a = me->attr(idx);
            // A table Set carries one row; tables without a known row size cannot be split.
            if (!a || a->length == 0 || used + a->length > kContentsLen) return fail(DecodeError::Format);
            attrs[a->name] = get_value(*a, c + used);
            used += a->length;
        }
        r.envelope["attrs"] = std::move(attrs);
        break;
    }
    case kGet:
        r.envelope["attr_mask"] = be16(c);
        break;
    case kMibUploadNext:
        r.seq = be16(c);
        break;
    default:
        break;
    }
    return r;
}

std::vector<std::uint8_t> response(std::uint16_t tci, std::uint8_t op, std::uint16_t cls, std::uint16_t instance,
                                   const Contents& contents) {
    std::vector<std::uint8_t> out(kWireLen, 0);
    put16(out.data(), tci);
    out[2] = op == kAvc ? op : static_cast<std::uint8_t>(0x20 | op);  // AK for responses
    out[3] = kBaselineDevice;
    put16(out.data() + 4, cls);
    put16(out.data() + 6, instance);
    std::copy(contents.begin(), contents.end(), out.begin() + kHeaderLen);
    put16(out.data() + kMessageLen + 2, kMessageLen);  // SDU length 0x0028
    return out;
}

std::vector<std::uint8_t> encode_upstream(const json& msg) {
    const std::uint8_t op = msg.value("op", 0) & 0x1F;
    const std::uint16_t cls = msg.value("class", 0);
    const std::uint16_t inst = msg.value("instance", 0);
    std::uint8_t result = msg.value("result", 0);
    const json& attrs = msg.contains("attrs") ? msg["attrs"] : json();
    const MeDef* me = find_me(cls);
    Contents c{};
    switch (op) {
    case kAvc:
        put16(c.data(), pack(me, attrs, std::nullopt, c.data() + 2, kSetValues));
        return response(0, op, cls, inst, c);
    case kGet: {
        std::uint16_t failed = 0;
        const std::uint16_t asked = msg.value("attr_mask", 0);
        const std::uint16_t got = result == kSuccess ? pack(me, attrs, asked, c.data() + 3, kGetValues, &failed) : 0;
        if (failed && result == kSuccess) result = kAttributesFailed;
        c[0] = result;
        put16(c.data() + 1, got);
        put16(c.data() + 30, failed);
        break;
    }
    case kMibUpload:
        put16(c.data(), msg.value("extra", json::object()).value("upload_count", 0));
        break;
    case kMibUploadNext: {
        const auto chunks = upload_chunks(json::array({msg}));
        if (!chunks.empty()) c = chunks.front();
        break;
    }
    default:
        c[0] = result;
        break;
    }
    return response(msg.value("tci", 0), op, cls, inst, c);
}

std::vector<Contents> upload_chunks(const json& instances) {
    std::vector<Contents> out;
    for (const auto& i : instances) {
        const std::uint16_t cls = i.value("class", 0);
        const std::uint16_t inst = i.value("instance", 0);
        const json& attrs = i.contains("attrs") ? i["attrs"] : json();
        const MeDef* me = find_me(cls);
        std::uint16_t remaining = 0;
        if (me && attrs.is_object())
            for (const auto& a : me->attrs)
                if (a.kind != Kind::Table && attrs.contains(a.name)) remaining |= bit(a.index);
        do {
            Contents c{};
            put16(c.data(), cls);
            put16(c.data() + 2, inst);
            const std::uint16_t mask = pack(me, attrs, remaining, c.data() + 6, kUploadValues);
            put16(c.data() + 4, mask);
            out.push_back(c);
            if (!mask) break;  // an attribute larger than a message: give up on the rest
            remaining &= static_cast<std::uint16_t>(~mask);
        } while (remaining);
    }
    return out;
}

}  // namespace vpai::omci
