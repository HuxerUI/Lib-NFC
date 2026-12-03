#include "nfc_platform.h"

#include <algorithm>
#include <array>
#include <limits>

namespace huxerui::nfc {
namespace {

constexpr std::string_view uri_prefixes[] = {
    "", "http://www.", "https://www.", "http://", "https://", "tel:", "mailto:",
    "ftp://anonymous:anonymous@", "ftp://ftp.", "ftps://", "sftp://", "smb://",
    "nfs://", "ftp://", "dav://", "news:", "telnet://", "imap:", "rtsp://",
    "urn:", "pop:", "sip:", "sips:", "tftp:", "btspp://", "btl2cap://",
    "btgoep://", "tcpobex://", "irdaobex://", "file://", "urn:epc:id:",
    "urn:epc:tag:", "urn:epc:pat:", "urn:epc:raw:", "urn:epc:", "urn:nfc:",
};

constexpr unsigned Value(std::byte byte) { return std::to_integer<unsigned>(byte); }

void Append(Bytes& out, std::string_view text) {
  const auto bytes = std::as_bytes(std::span(text));
  out.insert(out.end(), bytes.begin(), bytes.end());
}

void Append(Bytes& out, std::span<const std::byte> bytes) {
  out.insert(out.end(), bytes.begin(), bytes.end());
}

std::string String(std::span<const std::byte> bytes) {
  if (bytes.empty()) return {};
  return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

bool ValidUtf8(std::string_view text) {
  for (std::size_t offset = 0; offset < text.size();) {
    const auto first = static_cast<unsigned char>(text[offset++]);
    if (first < 0x80) continue;
    if (first < 0xC2 || first > 0xF4) return false;
    const unsigned length = first < 0xE0 ? 1 : first < 0xF0 ? 2 : 3;
    if (length > text.size() - offset) return false;
    const auto next = static_cast<unsigned char>(text[offset]);
    if ((first == 0xE0 && next < 0xA0) || (first == 0xED && next >= 0xA0) ||
        (first == 0xF0 && next < 0x90) || (first == 0xF4 && next >= 0x90)) return false;
    for (unsigned i = 0; i < length; ++i) {
      if ((static_cast<unsigned char>(text[offset++]) & 0xC0) != 0x80) return false;
    }
  }
  return true;
}

bool ValidLanguage(std::string_view language) {
  return !language.empty() && language.size() <= 63 &&
         std::ranges::all_of(language, [](unsigned char byte) {
           return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                  (byte >= '0' && byte <= '9') || byte == '-';
         });
}

bool ValidUri(std::string_view uri) {
  const auto colon = uri.find(':');
  const auto letter = [](unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
  return colon != std::string_view::npos && colon > 0 && letter(uri.front()) &&
         std::ranges::all_of(uri.substr(1, colon - 1), [&](unsigned char c) {
           return letter(c) || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
         }) && std::ranges::none_of(uri, [](unsigned char c) { return c <= 0x20 || c == 0x7F; }) && ValidUtf8(uri);
}

bool ValidRecord(const NdefRecord& record) {
  if (record.type.size() > 255 || record.id.size() > 255 ||
      record.payload.size() > std::numeric_limits<std::uint32_t>::max()) return false;
  switch (record.tnf) {
    case NdefTnf::Empty: return record.type.empty() && record.id.empty() && record.payload.empty();
    case NdefTnf::Unknown: return record.type.empty();
    case NdefTnf::WellKnown:
    case NdefTnf::Media:
    case NdefTnf::AbsoluteUri:
    case NdefTnf::External: return !record.type.empty();
  }
  return false;
}

bool HasType(const NdefRecord& record, char type) {
  return record.tnf == NdefTnf::WellKnown && record.type.size() == 1 &&
         Value(record.type.front()) == static_cast<unsigned char>(type);
}

std::optional<std::string> Utf16AsUtf8(std::span<const std::byte> bytes) {
  if (bytes.size() % 2 != 0) return std::nullopt;
  bool little_endian = false;
  if (bytes.size() >= 2) {
    auto first = (Value(bytes[0]) << 8) | Value(bytes[1]);
    little_endian = first == 0xFFFE;
    if (little_endian || first == 0xFEFF) bytes = bytes.subspan(2);
  }
  auto read = [&](std::size_t i) {
    return little_endian ? Value(bytes[i]) | (Value(bytes[i + 1]) << 8)
                         : (Value(bytes[i]) << 8) | Value(bytes[i + 1]);
  };
  std::string text;
  for (std::size_t i = 0; i < bytes.size(); i += 2) {
    auto code = read(i);
    if (code >= 0xD800 && code <= 0xDBFF) {
      if (bytes.size() - i < 4) return std::nullopt;
      const auto low = read(i += 2);
      if (low < 0xDC00 || low > 0xDFFF) return std::nullopt;
      code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
    } else if (code >= 0xDC00 && code <= 0xDFFF) {
      return std::nullopt;
    }
    if (code < 0x80) {
      text.push_back(static_cast<char>(code));
      continue;
    }
    const int count = code < 0x800 ? 2 : code < 0x10000 ? 3 : 4;
    const unsigned prefix = count == 2 ? 0xC0 : count == 3 ? 0xE0 : 0xF0;
    text.push_back(static_cast<char>(prefix | (code >> ((count - 1) * 6))));
    for (int shift = (count - 2) * 6; shift >= 0; shift -= 6) {
      text.push_back(static_cast<char>(0x80 | ((code >> shift) & 0x3F)));
    }
  }
  return text;
}
} // namespace

NfcResult<NdefRecord> MakeTextRecord(std::string_view utf8, std::string_view language) {
  if (!ValidLanguage(language) || !ValidUtf8(utf8)) {
    return detail::Failure<NdefRecord>(ErrorCode::InvalidArgument, "Expected UTF-8 text and a language code.");
  }
  NdefRecord record{NdefTnf::WellKnown, {std::byte{'T'}}, {}, {std::byte(language.size())}};
  Append(record.payload, language);
  Append(record.payload, utf8);
  return NfcResult<NdefRecord>::Success(std::move(record));
}

NfcResult<NdefRecord> MakeUriRecord(std::string_view uri) {
  if (!ValidUri(uri)) return detail::Failure<NdefRecord>(ErrorCode::InvalidArgument, "Expected an absolute URI.");
  std::size_t prefix = 0;
  for (std::size_t i = 1; i < std::size(uri_prefixes); ++i) {
    if (uri.starts_with(uri_prefixes[i]) && uri_prefixes[i].size() > uri_prefixes[prefix].size()) prefix = i;
  }
  NdefRecord record{NdefTnf::WellKnown, {std::byte{'U'}}, {}, {std::byte(prefix)}};
  Append(record.payload, uri.substr(uri_prefixes[prefix].size()));
  return NfcResult<NdefRecord>::Success(std::move(record));
}

NfcResult<NdefText> DecodeTextRecord(const NdefRecord& record) {
  if (!HasType(record, 'T') || record.payload.empty()) {
    return detail::Failure<NdefText>(ErrorCode::InvalidNdef, "Expected a well-known NDEF Text record.");
  }
  const auto flags = Value(record.payload.front());
  const auto length = flags & 0x3F;
  const auto data = std::span(record.payload).subspan(1);
  if ((flags & 0x40) || length > data.size()) {
    return detail::Failure<NdefText>(ErrorCode::InvalidNdef, "Invalid NDEF Text record header.");
  }
  auto language = String(data.first(length));
  auto text = (flags & 0x80) ? Utf16AsUtf8(data.subspan(length))
                             : std::optional(String(data.subspan(length)));
  if (!ValidLanguage(language) || !text || !ValidUtf8(*text)) {
    return detail::Failure<NdefText>(ErrorCode::InvalidNdef, "Invalid NDEF Text record encoding.");
  }
  return NfcResult<NdefText>::Success({std::move(*text), std::move(language)});
}

NfcResult<std::string> DecodeUriRecord(const NdefRecord& record) {
  if (!HasType(record, 'U') || record.payload.empty() || Value(record.payload[0]) >= std::size(uri_prefixes)) {
    return detail::Failure<std::string>(ErrorCode::InvalidNdef, "Expected a well-known NDEF URI record.");
  }
  std::string uri(uri_prefixes[Value(record.payload[0])]);
  uri += String(std::span(record.payload).subspan(1));
  if (!ValidUri(uri)) return detail::Failure<std::string>(ErrorCode::InvalidNdef, "Invalid NDEF URI.");
  return NfcResult<std::string>::Success(std::move(uri));
}

NfcResult<std::size_t> EncodedNdefSize(const NdefMessage& message) {
  if (message.empty()) return detail::Failure<std::size_t>(ErrorCode::InvalidNdef, "An NDEF message requires a record.");
  std::size_t size = 0;
  for (const auto& record : message) {
    if (!ValidRecord(record)) return detail::Failure<std::size_t>(ErrorCode::InvalidNdef, "Invalid NDEF record.");
    const auto overhead = 2 + (record.payload.size() <= 255 ? 1 : 4) + (record.id.empty() ? 0 : 1) +
                          record.type.size() + record.id.size();
    if (overhead > std::numeric_limits<std::size_t>::max() - size ||
        record.payload.size() > std::numeric_limits<std::size_t>::max() - size - overhead) {
      return detail::Failure<std::size_t>(ErrorCode::CapacityExceeded, "Encoded NDEF message is too large.");
    }
    size += overhead + record.payload.size();
  }
  return NfcResult<std::size_t>::Success(size);
}

namespace detail {

NfcResult<Bytes> EncodeNdef(const NdefMessage& message) {
  auto size = EncodedNdefSize(message);
  if (!size.Succeeded()) return NfcResult<Bytes>::Failure(size.Error());
  Bytes bytes;
  bytes.reserve(size.Value());
  for (std::size_t i = 0; i < message.size(); ++i) {
    const auto& record = message[i];
    const bool short_record = record.payload.size() <= 255;
    bytes.push_back(std::byte(static_cast<unsigned>(record.tnf) | (i == 0 ? 0x80 : 0) |
                             (i + 1 == message.size() ? 0x40 : 0) |
                             (short_record ? 0x10 : 0) | (record.id.empty() ? 0 : 0x08)));
    bytes.push_back(std::byte(record.type.size()));
    for (int shift = short_record ? 0 : 24; shift >= 0; shift -= 8) {
      bytes.push_back(std::byte((record.payload.size() >> shift) & 0xFF));
    }
    if (!record.id.empty()) bytes.push_back(std::byte(record.id.size()));
    Append(bytes, record.type);
    Append(bytes, record.id);
    Append(bytes, record.payload);
  }
  return NfcResult<Bytes>::Success(std::move(bytes));
}

NfcResult<NdefMessage> DecodeNdef(std::span<const std::byte> bytes) {
  const auto invalid = [] { return Failure<NdefMessage>(ErrorCode::InvalidNdef, "Malformed NDEF message."); };
  NdefMessage message;
  bool first = true;
  bool chunking = false;
  NdefRecord record;
  while (bytes.size() >= 3) {
    unsigned flags = Value(bytes[0]);
    const bool more = (flags & 0x20) != 0;
    const bool last = (flags & 0x40) != 0;
    const bool has_id = (flags & 0x08) != 0;
    const unsigned tnf = flags & 7;
    const unsigned type_size = Value(bytes[1]);
    const std::size_t size_bytes = flags & 0x10 ? 1 : 4;
    const std::size_t header_size = 2 + size_bytes + (has_id ? 1 : 0);
    if (header_size > bytes.size() || ((flags & 0x80) != 0) != first ||
        (more && last) || (chunking ? tnf != 6 || type_size || has_id : tnf > 5) ||
        (tnf == 0 && (more || has_id))) return invalid();
    std::size_t payload_size = 0;
    for (auto byte : bytes.subspan(2, size_bytes)) payload_size = (payload_size << 8) | Value(byte);
    const unsigned id_size = has_id ? Value(bytes[header_size - 1]) : 0;
    bytes = bytes.subspan(header_size);
    if (type_size + id_size > bytes.size() || payload_size > bytes.size() - type_size - id_size) return invalid();
    if (!chunking) {
      record = {static_cast<NdefTnf>(tnf), {}, {}, {}};
      Append(record.type, bytes.first(type_size));
      Append(record.id, bytes.subspan(type_size, id_size));
    }
    bytes = bytes.subspan(type_size + id_size);
    Append(record.payload, bytes.first(payload_size));
    bytes = bytes.subspan(payload_size);
    if (!more) {
      if (!ValidRecord(record)) return invalid();
      message.push_back(std::move(record));
    }
    if (last) return bytes.empty() ? NfcResult<NdefMessage>::Success(std::move(message)) : invalid();
    first = false;
    chunking = more;
  }
  return invalid();
}

bool IsExtendedApdu(std::span<const std::byte> command) {
  return command.size() > 5 && command[4] == std::byte{0};
}

bool IsCommandApdu(std::span<const std::byte> command) {
  if (command.size() < 4) return false;
  if (command.size() <= 5) return true;
  if (!IsExtendedApdu(command)) {
    const auto lc = Value(command[4]);
    return command.size() == 5 + lc || command.size() == 6 + lc;
  }
  if (command.size() < 7) return false;
  if (command.size() == 7) return true;
  const auto lc = (Value(command[5]) << 8) | Value(command[6]);
  return lc && (command.size() == 7 + lc || command.size() == 9 + lc);
}

NfcResult<ApduResponse> DecodeApdu(Bytes response) {
  if (response.size() < 2) return Failure<ApduResponse>(ErrorCode::IoError, "Missing APDU status bytes.");
  const auto sw2 = std::to_integer<std::uint8_t>(response.back());
  response.pop_back();
  const auto sw1 = std::to_integer<std::uint8_t>(response.back());
  response.pop_back();
  return NfcResult<ApduResponse>::Success({std::move(response), sw1, sw2});
}

} // namespace detail
} // namespace nfc
