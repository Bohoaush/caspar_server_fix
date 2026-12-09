/*
 * Copyright (c) 2011 Sveriges Television AB <info@casparcg.com>
 *
 * This file is part of CasparCG (www.casparcg.com).
 *
 * CasparCG is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * CasparCG is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with CasparCG. If not, see <http://www.gnu.org/licenses/>.
 */

#include "teletext.h"

#include <common/base64.h>
#include <common/except.h>
#include <common/log.h>
#include <common/utf.h>

#include <boost/algorithm/string.hpp>
#include <boost/property_tree/ptree.hpp>

#include <algorithm>

namespace caspar { namespace ffmpeg {

namespace {

// Size of a teletext line without clock run-in and framing code.
constexpr size_t TELETEXT_LINE_SIZE = 42;
// Size of an OP-47 / VBI packet as used by the decklink consumer (0x55 0x55 0x27 + 42 bytes).
constexpr size_t OP47_PACKET_SIZE = 45;

// EN 300 472
constexpr uint8_t DATA_IDENTIFIER_EBU    = 0x10;
constexpr uint8_t DATA_UNIT_SUBTITLE     = 0x03;
constexpr uint8_t DATA_UNIT_STUFFING     = 0xFF;
constexpr uint8_t DATA_UNIT_LENGTH       = 0x2C;
constexpr uint8_t FRAMING_CODE           = 0xE4;
constexpr size_t  DATA_UNITS_PER_PES     = 3; // 45 byte PES header + 1 + 3 * 46 = 184 bytes (one TS packet)
constexpr uint8_t TELETEXT_TYPE_SUBTITLE = 0x02;

uint8_t reverse_bits(uint8_t b)
{
    b = static_cast<uint8_t>((b & 0xF0) >> 4 | (b & 0x0F) << 4);
    b = static_cast<uint8_t>((b & 0xCC) >> 2 | (b & 0x33) << 2);
    b = static_cast<uint8_t>((b & 0xAA) >> 1 | (b & 0x55) << 1);
    return b;
}

std::vector<uint8_t> decode_line(const std::string& base64)
{
    auto data = caspar::from_base64(base64);
    if (data.size() == OP47_PACKET_SIZE) {
        data.erase(data.begin(), data.begin() + (OP47_PACKET_SIZE - TELETEXT_LINE_SIZE));
    }
    if (data.size() != TELETEXT_LINE_SIZE) {
        CASPAR_THROW_EXCEPTION(user_error() << msg_info("Invalid packet size for OP47: " + std::to_string(data.size()) +
                                                        " (expected 45 or 42)"));
    }
    return data;
}

void set_page(teletext_config& config, const std::string& page)
{
    if (page.size() != 3 || page[0] < '1' || page[0] > '8') {
        CASPAR_THROW_EXCEPTION(user_error() << msg_info("Invalid teletext page: " + page + " (expected 100-8FF)"));
    }
    config.magazine = static_cast<uint8_t>(page[0] - '0');
    config.page     = static_cast<uint8_t>(std::stoi(page.substr(1), nullptr, 16));
}

} // namespace

teletext_config parse_teletext_config(const boost::property_tree::wptree& ptree)
{
    teletext_config config;

    auto tree = ptree.get_child_optional(L"teletext");
    if (!tree) {
        return config;
    }

    config.enable   = true;
    config.line     = static_cast<uint8_t>(tree->get(L"line", static_cast<int>(config.line)));
    config.field2   = tree->get(L"field2", config.field2);
    config.language = u8(tree->get(L"language", u16(config.language)));
    set_page(config, u8(tree->get(L"page", std::wstring(L"888"))));

    auto dummy_header = u8(tree->get(L"dummy-header", std::wstring()));
    if (!dummy_header.empty()) {
        config.dummy_header = decode_line(dummy_header);
    }

    return config;
}

teletext_config parse_teletext_options(teletext_config config, std::map<std::string, std::string>& options)
{
    const auto take = [&](const std::string& name) -> std::optional<std::string> {
        auto it = options.find(name);
        if (it == options.end()) {
            return {};
        }
        config.enable = true;
        auto value    = std::move(it->second);
        options.erase(it);
        return value;
    };

    if (auto value = take("teletext")) {
        config.enable = value->empty() || *value != "0";
    }
    if (auto value = take("teletext_line")) {
        config.line = static_cast<uint8_t>(std::stoi(*value));
    }
    if (auto value = take("teletext_field2")) {
        config.field2 = value->empty() || *value == "1" || boost::iequals(*value, "true");
    }
    if (auto value = take("teletext_lang")) {
        config.language = *value;
    }
    if (auto value = take("teletext_page")) {
        set_page(config, *value);
    }
    if (auto value = take("teletext_dummy_header")) {
        config.dummy_header = value->empty() ? std::vector<uint8_t>() : decode_line(*value);
    }

    return config;
}

const std::wstring teletext_encoder::Name = L"OP47";

teletext_encoder::teletext_encoder(teletext_config config)
    : config_(std::move(config))
{
    if (config_.line < 7 || config_.line > 22) {
        CASPAR_LOG(warning) << L"[ffmpeg] Teletext line " << static_cast<int>(config_.line)
                            << L" is outside of the usual range 7-22.";
    }
    config_.line &= 0x1F;
}

bool teletext_encoder::try_push_data(const std::vector<std::wstring>& params)
{
    if (params.size() < 2 || !boost::iequals(params.at(0), Name)) {
        return false;
    }

    std::vector<std::vector<uint8_t>> lines;
    try {
        for (size_t n = 1; n < params.size(); ++n) {
            lines.push_back(decode_line(u8(params.at(n))));
        }
    } catch (...) {
        CASPAR_LOG_CURRENT_EXCEPTION();
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& line : lines) {
        lines_.push_back(std::move(line));
    }
    return true;
}

std::optional<std::vector<uint8_t>> teletext_encoder::pop_line(bool field2)
{
    if (field2 && !config_.field2) {
        return {};
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (lines_.empty()) {
        return {};
    }
    auto line = std::move(lines_.front());
    lines_.pop_front();
    return line;
}

void teletext_encoder::restore_line(std::vector<uint8_t> line)
{
    std::lock_guard<std::mutex> lock(mutex_);
    lines_.push_front(std::move(line));
}

std::vector<uint8_t> teletext_encoder::encode_pes_payload(const std::optional<std::vector<uint8_t>>& line,
                                                          bool                                       field2) const
{
    const std::vector<uint8_t>* data = nullptr;
    if (line) {
        data = &*line;
    } else if (!config_.dummy_header.empty() && (!field2 || config_.field2)) {
        data = &config_.dummy_header;
    }

    std::vector<uint8_t> payload;
    payload.reserve(1 + DATA_UNITS_PER_PES * (2 + DATA_UNIT_LENGTH));
    payload.push_back(DATA_IDENTIFIER_EBU);

    size_t units = 0;
    if (data) {
        payload.push_back(DATA_UNIT_SUBTITLE);
        payload.push_back(DATA_UNIT_LENGTH);
        // reserved_future_use (2) | field_parity (1) | line_offset (5)
        payload.push_back(static_cast<uint8_t>(0xC0 | (field2 ? 0x00 : 0x20) | config_.line));
        payload.push_back(FRAMING_CODE);
        // EN 300 472 carries the bits in transmission order, OP-47 packets are LSB first.
        for (auto b : *data) {
            payload.push_back(reverse_bits(b));
        }
        ++units;
    }

    for (; units < DATA_UNITS_PER_PES; ++units) {
        payload.push_back(DATA_UNIT_STUFFING);
        payload.push_back(DATA_UNIT_LENGTH);
        payload.insert(payload.end(), DATA_UNIT_LENGTH, 0xFF);
    }

    return payload;
}

std::vector<uint8_t> teletext_encoder::descriptor_extradata() const
{
    return {static_cast<uint8_t>(TELETEXT_TYPE_SUBTITLE << 3 | (config_.magazine & 0x07)), config_.page};
}

}} // namespace caspar::ffmpeg
