import subprocess
import tempfile
import unittest
from pathlib import Path

from ios_source import RUNTIME_DIR


DRIVER = r"""
#include "PadMacroPlayer.h"
#include <iostream>

static std::string Play(PadMacroPlayer& player, int polls, double poll_ms = 1000.0 / 60)
{
	std::string out;
	for (int i = 0; i < polls; i++)
		out += static_cast<char>('0' + player.Poll(poll_ms));
	return out;
}

int main()
{
	PadMacroPlayer player;
	player.Start("cross", {{1, 33, 33}, {0, 66, 66}}, 0);
	std::cout << Play(player, 12) << "\n";
	player.Start("cross", {{1, 1, 1}, {0, 1, 1}}, 3);
	std::cout << Play(player, 8) << " " << player.IsPlaying() << "\n";

	player.Start("a", {{1, 40, 40}, {0, 60, 60}}, 0);
	std::string line = Play(player, 600);
	int presses = line[0] == '1';
	for (size_t i = 1; i < line.size(); i++)
		presses += line[i - 1] == '0' && line[i] == '1';
	std::cout << presses << "\n";

	player.Start("b", {{2, 1000, 1000}}, 0);
	player.Stop("a");
	std::cout << Play(player, 2) << player.IsPlaying("a") << player.IsPlaying("b") << "\n";
	player.StopAll();

	player.Start("random", {{1, 17, 17}, {0, 17, 170}}, 0);
	line = Play(player, 6000) + "1";
	size_t shortest = 99, longest = 0;
	for (size_t from = line.find('0'); from != std::string::npos; from = line.find('0', line.find('1', from)))
	{
		const size_t length = line.find('1', from) - from;
		shortest = std::min(shortest, length);
		longest = std::max(longest, length);
	}
	std::cout << (shortest <= 2) << (longest >= 9 && longest <= 11) << "\n";
}
"""


class PadMacroPlayerTests(unittest.TestCase):
    def test_patterns_in_game_time(self):
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "main.cpp").write_text(DRIVER, encoding="utf-8")
            exe = Path(tmp) / "driver"
            subprocess.run(["c++", "-std=c++20", "-I", str(RUNTIME_DIR), str(Path(tmp) / "main.cpp"), "-o", str(exe)], check=True)
            out = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
        # Two polls down and four up, three short bursts, 10 presses a second, one pattern outliving another, random gaps.
        self.assertEqual(out.stdout.split("\n")[:-1], ["110000110000", "10101000 0", "100", "2201", "11"])


if __name__ == "__main__":
    unittest.main()
