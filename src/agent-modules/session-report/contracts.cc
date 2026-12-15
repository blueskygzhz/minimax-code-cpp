#include "agent-modules/session-report/contracts.h"

#include <array>
#include <cstdint>
#include <cstdio>

namespace mcode::agent_modules::session_report {

namespace {

constexpr std::uint32_t kRound[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

std::uint32_t RotateRight(std::uint32_t value, int bits) {
  return (value >> bits) | (value << (32 - bits));
}

std::array<std::uint8_t, 32> Sha256(const std::string& input) {
  std::uint32_t hash[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                           0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  std::string message = input;
  const std::uint64_t bit_length = static_cast<std::uint64_t>(input.size()) * 8;
  message.push_back(static_cast<char>(0x80));
  while (message.size() % 64 != 56) message.push_back('\0');
  for (int shift = 56; shift >= 0; shift -= 8) {
    message.push_back(static_cast<char>((bit_length >> shift) & 0xff));
  }

  for (std::size_t chunk = 0; chunk < message.size(); chunk += 64) {
    std::uint32_t words[64] = {0};
    for (int i = 0; i < 16; ++i) {
      words[i] = (static_cast<std::uint8_t>(message[chunk + i * 4]) << 24) |
                 (static_cast<std::uint8_t>(message[chunk + i * 4 + 1]) << 16) |
                 (static_cast<std::uint8_t>(message[chunk + i * 4 + 2]) << 8) |
                 static_cast<std::uint8_t>(message[chunk + i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
      const std::uint32_t s0 =
          RotateRight(words[i - 15], 7) ^ RotateRight(words[i - 15], 18) ^ (words[i - 15] >> 3);
      const std::uint32_t s1 =
          RotateRight(words[i - 2], 17) ^ RotateRight(words[i - 2], 19) ^ (words[i - 2] >> 10);
      words[i] = words[i - 16] + s0 + words[i - 7] + s1;
    }
    std::uint32_t a = hash[0], b = hash[1], c = hash[2], d = hash[3];
    std::uint32_t e = hash[4], f = hash[5], g = hash[6], h = hash[7];
    for (int i = 0; i < 64; ++i) {
      const std::uint32_t s1 = RotateRight(e, 6) ^ RotateRight(e, 11) ^ RotateRight(e, 25);
      const std::uint32_t ch = (e & f) ^ (~e & g);
      const std::uint32_t temp1 = h + s1 + ch + kRound[i] + words[i];
      const std::uint32_t s0 = RotateRight(a, 2) ^ RotateRight(a, 13) ^ RotateRight(a, 22);
      const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const std::uint32_t temp2 = s0 + maj;
      h = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }
    hash[0] += a;
    hash[1] += b;
    hash[2] += c;
    hash[3] += d;
    hash[4] += e;
    hash[5] += f;
    hash[6] += g;
    hash[7] += h;
  }

  std::array<std::uint8_t, 32> out{};
  for (int i = 0; i < 8; ++i) {
    out[i * 4] = static_cast<std::uint8_t>(hash[i] >> 24);
    out[i * 4 + 1] = static_cast<std::uint8_t>(hash[i] >> 16);
    out[i * 4 + 2] = static_cast<std::uint8_t>(hash[i] >> 8);
    out[i * 4 + 3] = static_cast<std::uint8_t>(hash[i]);
  }
  return out;
}

}  // namespace

std::string SerializeCanonicalJson(const nlohmann::json& value) {
  // nlohmann::json orders object keys, matching serializeCanonicalJson.
  return value.dump(2) + "\n";
}

nlohmann::json ToJson(const LlmCallEnvelope& envelope) {
  nlohmann::json tools = nlohmann::json::array();
  for (const ToolEnvelope& tool : envelope.tools) {
    tools.push_back(
        nlohmann::json{{"name", tool.name}, {"description", tool.description},
                       {"parameters", tool.parameters}});
  }
  nlohmann::json out{{"schemaVersion", 1},
                     {"systemPrompt", envelope.system_prompt},
                     {"tools", tools},
                     {"model", envelope.model},
                     {"provider", envelope.provider},
                     {"api", envelope.api},
                     {"thinkingLevel", envelope.thinking_level}};
  if (envelope.max_tokens > 0) out["maxTokens"] = envelope.max_tokens;
  if (envelope.host_max_output_tokens > 0) {
    out["hostMaxOutputTokens"] = envelope.host_max_output_tokens;
  }
  if (!envelope.output_schema.is_null()) out["outputSchema"] = envelope.output_schema;
  return out;
}

std::string Fingerprint(const std::string& canonical_json) {
  const std::array<std::uint8_t, 32> digest = Sha256(canonical_json);
  std::string hex;
  hex.reserve(64);
  char buffer[3];
  for (std::uint8_t byte : digest) {
    std::snprintf(buffer, sizeof(buffer), "%02x", byte);
    hex.append(buffer, 2);
  }
  return hex;
}

}  // namespace mcode::agent_modules::session_report
