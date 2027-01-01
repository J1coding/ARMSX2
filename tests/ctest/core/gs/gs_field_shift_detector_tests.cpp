// SPDX-FileCopyrightText: 2026 ARMSX2 Contributors
// SPDX-License-Identifier: GPL-3.0+

// Pins that the field-shift detector's decision is not permanent.
//
// The detector watches a dozen fields and decides whether the game moves its projection half a
// line between fields. A decision taken on a boot logo or a static menu -- two fields that are the
// same picture, which reads as "no shift" -- used to stand until the renderer was reset, so a game
// whose 3D scenes do shift kept the unshifted presentation for the whole session. It also ignored
// a video-mode change once decided, although the picture it measured was gone. Now a decision is
// re-examined on a video-mode change and again every GS_FIELD_SHIFT_RECHECK_FIELDS fields, and the
// old decision stays in force while the new one is measured.
//
// Driven on the deviceless None backend: its readbacks come back zero, which is a flat picture,
// so every pair is uninformative and each round ends on the probe budget with the default. The vote
// tests give the readbacks a picture instead.

#include "GS/Renderers/Common/GSFieldShiftDetector.h"
#include "GS/Renderers/Common/GSFieldShiftPolicy.h"
#include "GS/Renderers/Null/GSDeviceNone.h"

#include <gtest/gtest.h>

#include <cstring>
#include <memory>
#include <vector>

namespace
{
	constexpr int kScale = 2;

	// Hands the detector a picture of uneven lines, moved down by *lines native lines.
	class PictureDownload final : public GSDownloadTexture
	{
	public:
		PictureDownload(u32 width, u32 height, GSTexture::Format format, const int* lines, const bool* done)
			: GSDownloadTexture(width, height, format)
			, m_lines(lines)
			, m_done(done)
			, m_buffer(GetBufferSize(width, height, format))
		{
		}

		void DoCopyFromTexture(
			const GSVector4i& drc, GSTexture*, const GSVector4i&, u32, bool use_transfer_pitch) override
		{
			m_current_pitch = GetTransferPitch(use_transfer_pitch ? static_cast<u32>(drc.width()) : m_width, 1);
			for (int row = 0; row < drc.height(); row++)
			{
				const u32 line = static_cast<u32>(row / kScale + 8 - *m_lines);
				std::memset(&m_buffer[row * m_current_pitch], (line * line * 37u) & 0xFF, m_current_pitch);
			}
			m_needs_flush = false;
		}

		bool Map(const GSVector4i&) override
		{
			m_map_pointer = m_buffer.data();
			return true;
		}

		void Unmap() override { m_map_pointer = nullptr; }
		void Flush() override {}
		bool Poll() override { return *m_done; }
#ifdef PCSX2_DEVBUILD
		void SetDebugName(std::string_view) override {}
#endif

	private:
		const int* m_lines;
		const bool* m_done;
		std::vector<u8> m_buffer;
	};

	class PictureDevice final : public GSDeviceNone
	{
	public:
		std::unique_ptr<GSDownloadTexture> CreateDownloadTexture(
			u32 width, u32 height, GSTexture::Format format) override
		{
			return std::make_unique<PictureDownload>(width, height, format, &m_lines, &m_done);
		}

		int m_lines = 0;
		bool m_done = true;
	};

	class GSFieldShiftDetectorLifetime : public ::testing::Test
	{
	protected:
		virtual std::unique_ptr<GSDevice> MakeDevice() { return std::make_unique<GSDeviceNone>(); }

		void SetUp() override
		{
			g_gs_device = MakeDevice();
			ASSERT_TRUE(g_gs_device->Create(GSVSyncMode::Disabled, false));
			m_merge = g_gs_device->CreateRenderTarget(1280, 896, GSTexture::Format::Color, false);
			ASSERT_NE(m_merge, nullptr);
		}

		void TearDown() override
		{
			m_detector.Reset();
			if (m_merge)
				g_gs_device->Recycle(m_merge);
			g_gs_device->Destroy();
			g_gs_device.reset();
		}

		void Feed(int fields, const GSVector2i& size = GSVector2i(1280, 896))
		{
			for (int i = 0; i < fields; i++, m_field++)
				m_detector.Update(m_merge, size, kScale, 0, m_field & 1);
		}

		void FeedUntilDecided()
		{
			for (int i = 0; i < 64 && m_detector.IsProbing(); i++)
				Feed(1);
			ASSERT_FALSE(m_detector.IsProbing()) << "no decision within 64 fields";
		}

		GSFieldShiftDetector m_detector;
		GSTexture* m_merge = nullptr;
		int m_field = 0;
	};

	class GSFieldShiftDetectorVote : public GSFieldShiftDetectorLifetime
	{
	protected:
		std::unique_ptr<GSDevice> MakeDevice() override { return std::make_unique<PictureDevice>(); }

		void FeedPicture(int lines, bool done = true)
		{
			PictureDevice* device = static_cast<PictureDevice*>(g_gs_device.get());
			device->m_lines = lines;
			device->m_done = done;
			Feed(1);
		}
	};
} // namespace

TEST_F(GSFieldShiftDetectorLifetime, ADecisionIsReexaminedAfterTheRecheckInterval)
{
	FeedUntilDecided();

	Feed(GS_FIELD_SHIFT_RECHECK_FIELDS - 1);
	EXPECT_FALSE(m_detector.IsProbing());

	Feed(1);
	EXPECT_TRUE(m_detector.IsProbing());
	EXPECT_FALSE(m_detector.IsPending()) << "the old decision stays in force while re-measuring";

	FeedUntilDecided();
}

TEST_F(GSFieldShiftDetectorLifetime, AVideoModeChangeReexaminesADecision)
{
	FeedUntilDecided();

	Feed(1, GSVector2i(1280, 1024));
	EXPECT_TRUE(m_detector.IsProbing());
	EXPECT_FALSE(m_detector.IsPending());
}

TEST_F(GSFieldShiftDetectorVote, OneRepeatedPictureDoesNotEndTheShift)
{
	// The first picture stays for four fields, then every field moves a line.
	for (int i = 0; i < 64 && m_detector.IsProbing(); i++)
		FeedPicture(i < 4 ? 0 : i & 1);

	ASSERT_FALSE(m_detector.IsProbing());
	EXPECT_TRUE(m_detector.WantsShift());
}

TEST_F(GSFieldShiftDetectorVote, EqualFieldsEndTheShift)
{
	for (int i = 0; i < 64 && m_detector.IsProbing(); i++)
		FeedPicture(0);

	ASSERT_FALSE(m_detector.IsProbing());
	EXPECT_FALSE(m_detector.WantsShift());
}

TEST_F(GSFieldShiftDetectorVote, AMovingPictureShownForTwoFieldsEndsTheShift)
{
	// 30 fps: both fields show one picture, and the next picture is a line further.
	for (int i = 0; i < 64 && m_detector.IsProbing(); i++)
		FeedPicture(i / 2);

	ASSERT_FALSE(m_detector.IsProbing());
	EXPECT_FALSE(m_detector.WantsShift());
}

TEST_F(GSFieldShiftDetectorVote, AFieldWithoutAFreeReadbackDoesNotStopTheVote)
{
	// The GPU falls behind for five fields, one more than there are readbacks.
	for (int i = 0; i < 64 && m_detector.IsProbing(); i++)
		FeedPicture(0, i < 3 || i >= 8);

	ASSERT_FALSE(m_detector.IsProbing());
	EXPECT_FALSE(m_detector.WantsShift());
}
