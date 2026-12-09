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

#pragma once

#include <boost/property_tree/ptree_fwd.hpp>

#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace caspar { namespace ffmpeg {

// Teletext (EBU / EN 300 472) subtitle track for the ffmpeg consumer.
//
// Data is fed with the same AMCP command and packet format as the OP-47 VANC strategy of the
// decklink consumer, so a client can drive both outputs identically:
//
//   APPLY 1-<port> OP47 <base64 packet> [<base64 packet> ...]
//
// Each packet is a 45 byte teletext VBI line (clock run-in 0x55 0x55, framing code 0x27,
// 42 bytes of magazine/packet address and data). One packet is sent per field, just like
// the decklink consumer does.
struct teletext_config
{
    bool                 enable   = false;
    uint8_t              line     = 21;    // VBI line offset of field 1 (7-22), same as decklink op42-sd-line
    bool                 field2   = false; // also send a line in field 2 (interlaced formats)
    std::string          language = "und"; // ISO 639-2 language for the PMT teletext descriptor
    uint8_t              magazine = 8;     // subtitle page magazine (1-8)
    uint8_t              page     = 0x88;  // subtitle page number (BCD, e.g. 0x88 for page 888)
    std::vector<uint8_t> dummy_header;     // sent when no data is queued (decklink op47-dummy-header)
};

// Reads the <teletext> element of a preconfigured ffmpeg consumer.
teletext_config parse_teletext_config(const boost::property_tree::wptree& ptree);

// Extracts the -teletext_* options from the ffmpeg consumer arguments (removing them from the map).
// Returns the config unchanged if no teletext option is present.
teletext_config parse_teletext_options(teletext_config config, std::map<std::string, std::string>& options);

class teletext_encoder
{
  public:
    static const std::wstring Name; // "OP47"

    explicit teletext_encoder(teletext_config config);

    const teletext_config& config() const { return config_; }

    // Handles APPLY parameters, params[0] must be "OP47".
    bool try_push_data(const std::vector<std::wstring>& params);

    // Pops the queued line (if any) to be sent with the given field.
    std::optional<std::vector<uint8_t>> pop_line(bool field2);

    // Puts a line popped with pop_line back at the front of the queue (used when a frame is dropped).
    void restore_line(std::vector<uint8_t> line);

    // Builds the payload of one DVB teletext PES packet (EN 300 472) for the given field.
    std::vector<uint8_t> encode_pes_payload(const std::optional<std::vector<uint8_t>>& line, bool field2) const;

    // Extradata used by the mpegts muxer to write the teletext descriptor (type, magazine, page).
    std::vector<uint8_t> descriptor_extradata() const;

  private:
    teletext_config                  config_;
    std::mutex                       mutex_;
    std::deque<std::vector<uint8_t>> lines_;
};

}} // namespace caspar::ffmpeg
