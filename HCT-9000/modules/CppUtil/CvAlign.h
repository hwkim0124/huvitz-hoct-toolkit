#pragma once

#include <opencv2/core/core.hpp>


namespace CppUtil
{
	// Axial alignment of repeated B-scans, used by CvProcess (not exported).
	// The functions give the same values, bit for bit, as the OpenCV 3.4.3 calls they stand in for. They are
	// faster because they leave out work that cannot change the result and keep their work images.
	namespace CvAlign
	{
		// Work images of findTranslationECC(). Kept by the caller, one set per thread, so that they are
		// allocated once and not for every image.
		struct EccWork
		{
			cv::Mat imageFloat, imageWarped, imageMask, preMask;
			cv::Mat gradientX, gradientY, jacobian;
			cv::Mat templateZM, error;
		};

		// Makes the smoothed float copy of the template that findTranslationECC() takes. It is the same for
		// every image compared with that template, so it is made once per template.
		void smoothTemplate(const cv::Mat& templ, cv::Mat& smoothed);

		// cv::findTransformECC() with MOTION_TRANSLATION, an identity start and no input mask.
		// Returns false where cv::findTransformECC() throws (correlation is NaN, or the iteration diverges).
		bool findTranslationECC(const cv::Mat& smoothedTemplate, const cv::Mat& image, int maxIters, double termEps,
			EccWork& work, float& transX, float& transY, double& ecc);

		// cv::warpAffine(INTER_CUBIC | WARP_INVERSE_MAP) with the matrix [1 0 0; 0 1 transY], followed by setting
		// negative results to 0. Returns false, leaving dst alone, for images it does not handle (not CV_32FC1).
		bool shiftRowsCubic(const cv::Mat& src, cv::Mat& dst, float transY);
	}
}
