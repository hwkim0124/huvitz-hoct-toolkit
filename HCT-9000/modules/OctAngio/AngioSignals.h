#pragma once


namespace OctAngio
{
	// Flow signals (decorrelation, differential and intensity) of one row of a B-scan, 8 pixels at a time with AVX2.
	// Used by AngioDecorr::calculateSignals() (not exported), which checks that the processor has AVX2 and FMA3.
	namespace AngioSignals
	{
		// Repeats that calculateRow() can take.
		constexpr int REPEATS_MAX = 16;

		// One B-scan line. The images are height x width floats without gaps between the rows, and the layers
		// have one row index for each of the width columns.
		struct LineData
		{
			int width;
			int height;
			int repeats;
			const float* const* amplitudes;		// one image for each repeat

			const int* uppers;					// signals are calculated from uppers to lowers
			const int* lowers;
			const int* ilms;
			const int* nfls;
			const int* opls;
			const int* ioss;

			int avgOffsetInn;					// axial averaging and threshold, above the IOS and from the IOS on
			int avgOffsetOut;
			float thresholdInn;
			float thresholdOut;
			bool macular;

			float* decorrs;
			float* differs;
			float* intenss;						// nullptr if not needed
		};

		// Fills one row of the output images, with 0 outside the layers. The values are, bit for bit, those of the
		// pixel by pixel calculation in AngioDecorr::calculateSignals(), except for a few pixels (about 1 %) where
		// this is not certain. Their columns are written to unsure (room for width + 1 values), and the caller has
		// to calculate them again. Returns the number of these columns.
		int calculateRow(const LineData& line, int row, int* unsure);
	}
}
