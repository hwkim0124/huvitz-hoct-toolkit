// This file is compiled for AVX2 and without the precompiled header (see OctAngio.vcxproj). Do not include headers
// with inline functions or templates (such as <algorithm> or OpenCV) here: the linker could take the AVX2 version of
// such a function for the whole module, which then fails on a processor without AVX2.
#include "AngioSignals.h"

#include <immintrin.h>

using namespace OctAngio;


namespace
{
	__forceinline int minOf(int a, int b) { return a < b ? a : b; }
	__forceinline int maxOf(int a, int b) { return a > b ? a : b; }

	// The signals are defined with std::pow(x, 2.0f), which for some values is not x * x: it is not always rounded to
	// the nearest float. The two can only differ where the exact square lies next to the middle between two floats, or
	// where it leaves the normal range. This marks these lanes.
	// It was checked for all 2^32 floats: x * x is std::pow(x, 2.0f) in every lane that is not marked (0.4 % of the
	// normal range is).
	// Do not call std::pow, or any other function, from the vector code to fill them in: the upper halves of the
	// AVX registers do not survive the call.
	__forceinline __m256 isSquareUnsure(__m256 x, __m256 square)
	{
		// Distance of the rounded from the exact square, against half the distance between two floats (2^-24 of the
		// power of two below the square), less a margin.
		const __m256 signBit = _mm256_set1_ps(-0.0f);
		const __m256 exponent = _mm256_castsi256_ps(_mm256_set1_epi32(0x7F800000));
		const __m256 halfStep = _mm256_set1_ps(5.9604644775390625e-8f * (1.0f - 1.0f / 256));

		const __m256 error = _mm256_andnot_ps(signBit, _mm256_fmsub_ps(x, x, square));
		const __m256 limit = _mm256_mul_ps(_mm256_and_ps(square, exponent), halfStep);

		__m256 sure = _mm256_cmp_ps(error, limit, _CMP_LT_OQ);
		sure = _mm256_and_ps(sure, _mm256_cmp_ps(square, _mm256_set1_ps(1e-30f), _CMP_GT_OQ));
		sure = _mm256_and_ps(sure, _mm256_cmp_ps(square, _mm256_set1_ps(1e+38f), _CMP_LT_OQ));
		sure = _mm256_or_ps(sure, _mm256_cmp_ps(x, _mm256_setzero_ps(), _CMP_EQ_OQ));
		return _mm256_xor_ps(sure, _mm256_castsi256_ps(_mm256_set1_epi32(-1)));
	}

	// Average of the rows y1 to y2, added up from the top.
	__forceinline __m256 averageRows(const float* column, int width, int y1, int y2, __m256i lanes)
	{
		__m256 sum = _mm256_setzero_ps();
		for (int y = y1; y <= y2; y++) {
			sum = _mm256_add_ps(sum, _mm256_maskload_ps(column + (size_t)y * width, lanes));
		}
		return _mm256_div_ps(sum, _mm256_set1_ps((float)maxOf(y2 - y1 + 1, 0)));
	}
}


int OctAngio::AngioSignals::calculateRow(const LineData& line, int row, int* unsure)
{
	const int AVASCULAR_HEIGHT = 7;

	const int width = line.width;
	const int height = line.height;
	const int repeats = line.repeats;

	const __m256 zero = _mm256_setzero_ps();
	const __m256 one = _mm256_set1_ps(1.0f);
	const __m256 half = _mm256_set1_ps(0.5f);
	const __m256 signBit = _mm256_set1_ps(-0.0f);
	const __m256i allBits = _mm256_set1_epi32(-1);
	const __m256i laneIndex = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);
	const __m256i rows = _mm256_set1_epi32(row);

	// Rows averaged for a pixel above the IOS (inn) and from the IOS on (out).
	const int inn1 = maxOf(row - line.avgOffsetInn, 0);
	const int inn2 = minOf(row + line.avgOffsetInn, height - 1);
	const int out1 = maxOf(row - line.avgOffsetOut, 0);
	const int out2 = minOf(row + line.avgOffsetOut, height - 1);

	int count = 0;

	for (int c = 0; c < width; c += 8) {
		// All 8 lanes, but for the last columns when the width is not a multiple of 8.
		const __m256i lanes = _mm256_cmpgt_epi32(_mm256_set1_epi32(width - c), laneIndex);

		const __m256i above = _mm256_cmpgt_epi32(_mm256_maskload_epi32(line.uppers + c, lanes), rows);
		const __m256i below = _mm256_cmpgt_epi32(rows, _mm256_maskload_epi32(line.lowers + c, lanes));
		const __m256 inside = _mm256_castsi256_ps(_mm256_andnot_si256(_mm256_or_si256(above, below), lanes));
		const int insideBits = _mm256_movemask_ps(inside);

		__m256 diffMax = zero;
		__m256 decoMax = zero;
		__m256 intsMax = zero;

		if (insideBits != 0) {
			const __m256 inner = _mm256_castsi256_ps(_mm256_cmpgt_epi32(_mm256_maskload_epi32(line.ioss + c, lanes), rows));
			const int innerBits = _mm256_movemask_ps(inner) & insideBits;
			const __m256 thresh = _mm256_blendv_ps(_mm256_set1_ps(line.thresholdOut), _mm256_set1_ps(line.thresholdInn), inner);

			__m256 amps[REPEATS_MAX];
			__m256 sqrs[REPEATS_MAX];
			__m256 over[REPEATS_MAX];
			__m256 anyOver = zero;
			__m256 doubt = zero;

			// Axial average of each repeat.
			for (int i = 0; i < repeats; i++) {
				const float* column = line.amplitudes[i] + c;

				if (line.avgOffsetInn == line.avgOffsetOut || innerBits == insideBits) {
					amps[i] = averageRows(column, width, inn1, inn2, lanes);
				}
				else if (innerBits == 0) {
					amps[i] = averageRows(column, width, out1, out2, lanes);
				}
				else {
					amps[i] = _mm256_blendv_ps(averageRows(column, width, out1, out2, lanes), averageRows(column, width, inn1, inn2, lanes), inner);
				}
				over[i] = _mm256_and_ps(_mm256_cmp_ps(amps[i], thresh, _CMP_GE_OQ), inside);
				anyOver = _mm256_or_ps(anyOver, over[i]);
			}

			const bool isOver = (_mm256_movemask_ps(anyOver) != 0);
			if (isOver) {
				for (int i = 0; i < repeats; i++) {
					sqrs[i] = _mm256_mul_ps(amps[i], amps[i]);
					doubt = _mm256_or_ps(doubt, isSquareUnsure(amps[i], sqrs[i]));
				}
			}

			// Suppression of the differential in the avascular layers.
			__m256 avascular = zero;
			__m256 supp = zero;
			if (line.macular) {
				const __m256i ilm = _mm256_maskload_epi32(line.ilms + c, lanes);
				const __m256i nfl = _mm256_add_epi32(_mm256_maskload_epi32(line.nfls + c, lanes), _mm256_set1_epi32(AVASCULAR_HEIGHT));
				const __m256i last = _mm256_min_epi32(nfl, _mm256_maskload_epi32(line.opls + c, lanes));
				avascular = _mm256_castsi256_ps(_mm256_xor_si256(_mm256_cmpgt_epi32(rows, last), allBits));

				const __m256 dmax = _mm256_cvtepi32_ps(_mm256_sub_epi32(nfl, ilm));
				const __m256 dist = _mm256_cvtepi32_ps(_mm256_sub_epi32(rows, ilm));
				supp = _mm256_and_ps(_mm256_sub_ps(one, _mm256_div_ps(dist, dmax)), _mm256_cmp_ps(dmax, zero, _CMP_GT_OQ));
			}

			// _mm256_max_ps(value, max) keeps max if the value is NaN, as std::max(max, value) does.
			for (int t = 1; t < repeats; t++) {
				for (int u = 0; u < repeats - t; u++) {
					const __m256 a1 = amps[u];
					const __m256 a2 = amps[u + t];

					if (line.intenss != nullptr) {
						intsMax = _mm256_max_ps(_mm256_mul_ps(_mm256_add_ps(a1, a2), half), intsMax);
					}
					if (!isOver) {
						continue;
					}

					const __m256 pairOver = _mm256_or_ps(over[u], over[u + t]);
					const __m256 delta = _mm256_sub_ps(a1, a2);
					const __m256 square = _mm256_mul_ps(delta, delta);
					doubt = _mm256_or_ps(doubt, _mm256_and_ps(isSquareUnsure(delta, square), pairOver));

					const __m256 deco = _mm256_and_ps(_mm256_div_ps(square, _mm256_add_ps(sqrs[u], sqrs[u + t])), pairOver);
					__m256 diff = _mm256_and_ps(_mm256_andnot_ps(signBit, delta), pairOver);
					diff = _mm256_blendv_ps(diff, _mm256_mul_ps(_mm256_mul_ps(deco, diff), supp), avascular);

					diffMax = _mm256_max_ps(diff, diffMax);
					decoMax = _mm256_max_ps(deco, decoMax);
				}
			}

			// Without a repeat over the threshold no square is used.
			const int doubtBits = _mm256_movemask_ps(_mm256_and_ps(doubt, anyOver));
			for (int i = 0; (doubtBits >> i) != 0; i++) {
				unsure[count] = c + i;
				count += ((doubtBits >> i) & 1);
			}
		}

		const size_t index = (size_t)row * width + c;
		_mm256_maskstore_ps(line.differs + index, lanes, _mm256_and_ps(diffMax, inside));
		_mm256_maskstore_ps(line.decorrs + index, lanes, _mm256_and_ps(decoMax, inside));
		if (line.intenss != nullptr) {
			_mm256_maskstore_ps(line.intenss + index, lanes, _mm256_and_ps(intsMax, inside));
		}
	}

	_mm256_zeroupper();
	return count;
}
