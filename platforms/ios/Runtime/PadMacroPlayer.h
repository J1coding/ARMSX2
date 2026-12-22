// PadMacroPlayer.h — plays button patterns in game time, one step per input poll
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <random>
#include <string>
#include <utility>
#include <vector>

class PadMacroPlayer
{
public:
	/// Holds `buttons` for a random time between the two. Every phase lasts at least one poll.
	struct Phase
	{
		uint32_t buttons;
		double min_ms;
		double max_ms;
	};

	/// `repeats` 0 plays until stopped.
	void Start(std::string name, std::vector<Phase> phases, uint32_t repeats)
	{
		Stop(name);
		if (!phases.empty())
			m_tracks.push_back({std::move(name), std::move(phases), repeats});
	}

	void Stop(const std::string& name)
	{
		std::erase_if(m_tracks, [&](const Track& track) { return track.name == name; });
	}

	void StopAll() { m_tracks.clear(); }

	bool IsPlaying() const { return !m_tracks.empty(); }

	bool IsPlaying(const std::string& name) const
	{
		return std::any_of(m_tracks.begin(), m_tracks.end(), [&](const Track& track) { return track.name == name; });
	}

	/// The buttons to hold until the next poll, `poll_ms` later.
	uint32_t Poll(double poll_ms)
	{
		uint32_t buttons = 0;
		for (auto track = m_tracks.begin(); track != m_tracks.end();)
		{
			if (track->left_ms <= 0)
			{
				if (track->started && ++track->phase == track->phases.size())
				{
					track->phase = 0;
					if (track->repeats && --track->repeats == 0)
					{
						track = m_tracks.erase(track);
						continue;
					}
				}
				track->started = true;
				const Phase& phase = track->phases[track->phase];
				// The overshoot carries over, so the pattern keeps its average speed.
				track->left_ms = std::max(track->left_ms, -poll_ms) +
					std::uniform_real_distribution<double>(phase.min_ms, phase.max_ms)(m_random);
			}
			track->left_ms -= poll_ms;
			buttons |= track->phases[track->phase].buttons;
			++track;
		}
		return buttons;
	}

private:
	struct Track
	{
		std::string name;
		std::vector<Phase> phases;
		uint32_t repeats;
		size_t phase = 0;
		double left_ms = 0;
		bool started = false;
	};

	std::vector<Track> m_tracks;
	std::minstd_rand m_random{std::random_device{}()};
};
