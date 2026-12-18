// SPDX-FileCopyrightText: 2026 ARMSX2 Contributors
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include <string>
#include <vector>

// A GS dump is several files made at different times: the dump itself, streamed while it records,
// the driver report, written when it opens, and the screenshot, written by a worker thread. They
// are handed to the user as one zip, so there is one file to move off a device and attach to a
// report.
namespace GSDumpBundle
{
	std::string ZipPath(const std::string& dump_base);

	/// Writes `zip_path` holding each existing file in `parts`, named by its file name, then
	/// deletes those files. A part that does not exist is left out: the screenshot can fail on its
	/// own and the rest of the dump is still worth keeping.
	///
	/// Returns false, with every part left where it was, when no part exists or the zip cannot be
	/// written: a dump must never be lost to the packaging. The zip appears at `zip_path` whole or
	/// not at all.
	bool Pack(const std::string& zip_path, const std::vector<std::string>& parts);

	/// Writes every file in the zip at `zip_path` into `dest_dir` (created if missing) under its own file name,
	/// with each `*.driver.json` passed through ScrubDriverReport (one it cannot read is left out). Returns the paths written, or an empty list,
	/// with nothing left behind, if the zip cannot be read or a file cannot be written. Entry names never reach
	/// outside `dest_dir`: only their last path component is used.
	std::vector<std::string> Unpack(const std::string& zip_path, const std::string& dest_dir);

	/// The driver report for sharing off the device: every `nodename` member (the host name) is dropped and
	/// every string that is an absolute path becomes its file name, so neither the user's folders nor an app
	/// container id leave with it. Text that is not a JSON object comes back empty.
	std::string ScrubDriverReport(const std::string& json);
} // namespace GSDumpBundle
