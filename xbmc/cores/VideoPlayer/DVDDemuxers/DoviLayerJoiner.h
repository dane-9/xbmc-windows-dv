/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <vector>

struct AVPacket;

/*!
 * \brief Joins the two HEVC streams of a dual-track Dolby Vision Profile 7
 * title, as on UHD Blu-ray, into single-track packets.
 *
 * The enhancement-layer stream also carries the RPUs. A joined packet holds the
 * base-layer picture, an enhancement-layer picture as UNSPEC63 NAL units and
 * the RPU of the base-layer picture. The layers may be coded in different
 * picture orders, so RPUs are matched by timestamp while enhancement-layer
 * pictures keep their decoding order.
 */
class CDoviLayerJoiner
{
public:
  void Push(const AVPacket& packet, bool enhancement);

  /*!
   * \brief Takes the next joined packet.
   *
   * \param[out] packet the joined packet
   * \param end whether no more packets will be pushed
   * \return false if more packets have to be pushed first
   */
  bool Take(AVPacket* packet, bool end);
  void Flush();

private:
  struct Picture
  {
    std::int64_t pts;
    bool key;
    std::vector<std::uint8_t> data;
  };

  void Align(const AVPacket& base);

  struct PacketDeleter
  {
    void operator()(AVPacket* packet) const;
  };

  std::deque<std::unique_ptr<AVPacket, PacketDeleter>> m_base;
  std::deque<Picture> m_enhancement;
  std::map<std::int64_t, std::vector<std::uint8_t>> m_rpus;
  // Whether the first queued enhancement picture belongs with the first queued base picture.
  bool m_aligned = false;
};
