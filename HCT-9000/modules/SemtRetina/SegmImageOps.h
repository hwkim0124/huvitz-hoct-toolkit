#pragma once

#include <opencv2/core.hpp>

namespace SemtRetina
{
	// One-pass forms of m.setTo(limit, m < limit) and m.setTo(limit, m > limit), which build
	// a mask image first. T is the element type of the single-channel image.
	template <typename T>
	inline void clampBelow(cv::Mat& m, T limit)
	{
		CV_DbgAssert(m.type() == cv::traits::Type<T>::value);
		const int rows = m.isContinuous() ? 1 : m.rows;
		const int cols = m.isContinuous() ? m.rows * m.cols : m.cols;

		for (int y = 0; y < rows; y++) {
			T* p = m.ptr<T>(y);
			for (int x = 0; x < cols; x++) {
				p[x] = (p[x] < limit) ? limit : p[x];
			}
		}
	}

	template <typename T>
	inline void clampAbove(cv::Mat& m, T limit)
	{
		CV_DbgAssert(m.type() == cv::traits::Type<T>::value);
		const int rows = m.isContinuous() ? 1 : m.rows;
		const int cols = m.isContinuous() ? m.rows * m.cols : m.cols;

		for (int y = 0; y < rows; y++) {
			T* p = m.ptr<T>(y);
			for (int x = 0; x < cols; x++) {
				p[x] = (p[x] > limit) ? limit : p[x];
			}
		}
	}
}
