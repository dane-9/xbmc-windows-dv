/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "DoviLayerJoiner.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <span>

extern "C"
{
#include <libavcodec/packet.h>
}

namespace
{
// Base-layer pictures to hold while waiting for the enhancement-layer stream.
constexpr std::size_t MAXIMUM_WAITING = 32;
// Enhancement-layer pictures and RPUs to keep for base-layer pictures to come.
constexpr std::size_t MAXIMUM_QUEUED = 64;

constexpr int NAL_UNSPEC62 = 62;
constexpr std::array<std::uint8_t, 4> START_CODE{0, 0, 0, 1};
constexpr std::array<std::uint8_t, 2> UNSPEC63_HEADER{63 << 1, 1};

// Calls handle with each NAL unit of an Annex B access unit.
template<typename Handler>
void ForEachNal(std::span<const std::uint8_t> data, Handler handle)
{
  constexpr std::array<std::uint8_t, 3> prefix{0, 0, 1};
  auto start = std::search(data.begin(), data.end(), prefix.begin(), prefix.end());
  while (start != data.end())
  {
    const auto begin = start + prefix.size();
    start = std::search(begin, data.end(), prefix.begin(), prefix.end());
    // Zero bytes before a start code aren't part of the NAL unit.
    auto end = start;
    while (end != begin && *(end - 1) == 0)
      --end;
    if (end - begin > 2)
      handle(std::span<const std::uint8_t>(begin, end));
  }
}

template<typename Range>
void Append(std::vector<std::uint8_t>& output, const Range& data)
{
  output.insert(output.end(), data.begin(), data.end());
}
} // namespace

void CDoviLayerJoiner::PacketDeleter::operator()(AVPacket* packet) const
{
  av_packet_free(&packet);
}

void CDoviLayerJoiner::Push(const AVPacket& packet, bool enhancement)
{
  if (!enhancement)
  {
    if (AVPacket* base = av_packet_clone(&packet))
      m_base.emplace_back(base);
    return;
  }

  Picture picture{packet.pts, (packet.flags & AV_PKT_FLAG_KEY) != 0, {}};
  std::vector<std::uint8_t> rpu;
  ForEachNal({packet.data, static_cast<std::size_t>(packet.size)},
             [&](std::span<const std::uint8_t> nal)
             {
               const bool isRpu = ((nal[0] >> 1) & 0x3f) == NAL_UNSPEC62;
               std::vector<std::uint8_t>& output = isRpu ? rpu : picture.data;
               Append(output, START_CODE);
               if (!isRpu)
                 Append(output, UNSPEC63_HEADER);
               Append(output, nal);
             });

  if (!rpu.empty())
    m_rpus.insert_or_assign(packet.pts, std::move(rpu));
  if (!picture.data.empty())
    m_enhancement.push_back(std::move(picture));

  if (m_rpus.size() > MAXIMUM_QUEUED)
    m_rpus.erase(m_rpus.begin());
  if (m_enhancement.size() > MAXIMUM_QUEUED)
  {
    m_enhancement.pop_front();
    m_aligned = false;
  }
}

void CDoviLayerJoiner::Align(const AVPacket& base)
{
  const auto match = std::ranges::find(m_enhancement, base.pts, &Picture::pts);
  if (match == m_enhancement.end() || (m_aligned && !match->key))
    return;
  m_enhancement.erase(m_enhancement.begin(), match);
  m_aligned = true;
}

bool CDoviLayerJoiner::Take(AVPacket* packet, bool end)
{
  if (m_base.empty())
    return false;

  const AVPacket& base = *m_base.front();
  if (!m_aligned || (base.flags & AV_PKT_FLAG_KEY))
    Align(base);

  const auto rpu = m_rpus.find(base.pts);
  const bool hasRpu = rpu != m_rpus.end();
  const bool hasPicture = m_aligned && !m_enhancement.empty();
  if (!(hasRpu && hasPicture) && !end && m_base.size() <= MAXIMUM_WAITING)
    return false;

  std::vector<std::uint8_t> extra;
  if (hasPicture)
  {
    extra = std::move(m_enhancement.front().data);
    m_enhancement.pop_front();
  }
  if (hasRpu)
  {
    Append(extra, rpu->second);
    m_rpus.erase(rpu);
  }
  else
    m_aligned = false;

  av_packet_unref(packet);
  av_packet_move_ref(packet, m_base.front().get());
  m_base.pop_front();

  const int size = packet->size;
  if (!extra.empty() && av_grow_packet(packet, static_cast<int>(extra.size())) == 0)
    std::memcpy(packet->data + size, extra.data(), extra.size());
  return true;
}

void CDoviLayerJoiner::Flush()
{
  m_base.clear();
  m_enhancement.clear();
  m_rpus.clear();
  m_aligned = false;
}
