#include "stdafx.h"
#include "CvAlign.h"

#include <emmintrin.h>
#include <climits>
#include <vector>

using namespace CppUtil;
using namespace cv;
using namespace std;


namespace
{
	// project_onto_jacobian_ECC() of OpenCV 3.4.3 (modules/video/src/ecc.cpp), unchanged.
	void projectOntoJacobian(const Mat& src1, const Mat& src2, Mat& dst)
	{
		int w;
		float* dstPtr = dst.ptr<float>(0);

		if (src1.cols != src2.cols) {
			// dst.cols == 1
			w = src2.cols;
			for (int i = 0; i < dst.rows; i++) {
				dstPtr[i] = (float)src2.dot(src1.colRange(i*w, (i + 1)*w));
			}
		}
		else {
			// dst is square (and symmetric)
			w = src2.cols / dst.cols;
			Mat mat;
			for (int i = 0; i < dst.rows; i++) {
				mat = Mat(src1.colRange(i*w, (i + 1)*w));
				dstPtr[i*(dst.rows + 1)] = (float)pow(norm(mat), 2);

				for (int j = i + 1; j < dst.cols; j++) {
					dstPtr[i*dst.cols + j] = (float)mat.dot(src2.colRange(j*w, (j + 1)*w));
					dstPtr[j*dst.cols + i] = dstPtr[i*dst.cols + j];
				}
			}
		}
	}


	// cv::warpAffine() places the source in steps of 1/32 pixel.
	const int SHIFT_STEPS = 32;
	const int SHIFT_BITS = 5;

	// Weights of cv::warpAffine()'s cubic interpolation for a shift of f/32 pixel along the rows and none along
	// the columns: tab[f][row tap * 4 + column tap], as in interpolateCubic() and initInterTab2D() of OpenCV 3.4.3
	// (modules/imgproc/src/imgwarp.cpp). The column weights are 0, 1, 0, 0; their taps are kept in the sums below
	// so that every sum has the terms, and with them the rounding, of OpenCV's.
	struct CubicWeights
	{
		float tab[SHIFT_STEPS][16];

		CubicWeights()
		{
			const float A = -0.75f;
			const float scale = 1.f / SHIFT_STEPS;
			for (int f = 0; f < SHIFT_STEPS; f++) {
				float vx[4], vy[4];
				for (int axis = 0; axis < 2; axis++) {
					const float x = (axis == 0 ? 0 : f)*scale;
					float* coeffs = (axis == 0 ? vx : vy);
					coeffs[0] = ((A*(x + 1) - 5 * A)*(x + 1) + 8 * A)*(x + 1) - 4 * A;
					coeffs[1] = ((A + 2)*x - (A + 3))*x*x + 1;
					coeffs[2] = ((A + 2)*(1 - x) - (A + 3))*(1 - x)*(1 - x) + 1;
					coeffs[3] = 1.f - coeffs[0] - coeffs[1] - coeffs[2];
				}
				for (int k1 = 0; k1 < 4; k1++) {
					for (int k2 = 0; k2 < 4; k2++) {
						tab[f][k1 * 4 + k2] = vy[k1] * vx[k2];
					}
				}
			}
		}
	};

	const CubicWeights& cubicWeights()
	{
		static const CubicWeights weights;
		return weights;
	}

	inline float clampNegative(float v)
	{
		return (v < 0.0f ? 0.0f : v);
	}

	// A pixel with some of its 4x4 taps outside the image: remapBicubic() of OpenCV 3.4.3 for a constant
	// border of 0. (sx, sy) is the first tap.
	float cubicBorderPixel(const float* S0, size_t sstep, int W, int H, int sx, int sy, const float* w)
	{
		if (sx >= W || sx + 4 <= 0 || sy >= H || sy + 4 <= 0) {
			return 0.0f;
		}
		int x[4], y[4];
		for (int i = 0; i < 4; i++) {
			x[i] = ((unsigned)(sx + i) < (unsigned)W) ? sx + i : -1;
			y[i] = ((unsigned)(sy + i) < (unsigned)H) ? sy + i : -1;
		}
		const float cval = 0.0f;
		float sum = cval * 1;
		for (int i = 0; i < 4; i++, w += 4) {
			const int yi = y[i];
			if (yi < 0) {
				continue;
			}
			const float* S = S0 + yi * sstep;
			if (x[0] >= 0) sum += (S[x[0]] - cval) * w[0];
			if (x[1] >= 0) sum += (S[x[1]] - cval) * w[1];
			if (x[2] >= 0) sum += (S[x[2]] - cval) * w[2];
			if (x[3] >= 0) sum += (S[x[3]] - cval) * w[3];
		}
		return sum;
	}

	// One output row: the four source rows from sy on, weighted by w, negative results set to 0.
	// Every sum is taken in the order remapBicubic() takes it.
	void cubicShiftRow(const float* S0, size_t sstep, int W, int H, int sy, const float* w, float* D)
	{
		int x = 0;

		if ((unsigned)sy < (unsigned)std::max(H - 3, 0) && W >= 4) {
			const float* r0 = S0 + (size_t)sy * sstep;
			const float* r1 = r0 + sstep;
			const float* r2 = r1 + sstep;
			const float* r3 = r2 + sstep;

			D[0] = clampNegative(cubicBorderPixel(S0, sstep, W, H, -1, sy, w));
			x = 1;

			__m128 vw[16];
			for (int i = 0; i < 16; i++) {
				vw[i] = _mm_set1_ps(w[i]);
			}
			const __m128 zero = _mm_setzero_ps();

			// Columns 1 .. W-3 have all their taps (x-1 .. x+2) inside the image.
			for (; x + 4 <= W - 2; x += 4) {
				const float* p = r0 + x - 1;
				__m128 sum = _mm_add_ps(_mm_mul_ps(_mm_loadu_ps(p), vw[0]), _mm_mul_ps(_mm_loadu_ps(p + 1), vw[1]));
				sum = _mm_add_ps(sum, _mm_mul_ps(_mm_loadu_ps(p + 2), vw[2]));
				sum = _mm_add_ps(sum, _mm_mul_ps(_mm_loadu_ps(p + 3), vw[3]));

				p = r1 + x - 1;
				__m128 row = _mm_add_ps(_mm_mul_ps(_mm_loadu_ps(p), vw[4]), _mm_mul_ps(_mm_loadu_ps(p + 1), vw[5]));
				row = _mm_add_ps(row, _mm_mul_ps(_mm_loadu_ps(p + 2), vw[6]));
				row = _mm_add_ps(row, _mm_mul_ps(_mm_loadu_ps(p + 3), vw[7]));
				sum = _mm_add_ps(sum, row);

				p = r2 + x - 1;
				row = _mm_add_ps(_mm_mul_ps(_mm_loadu_ps(p), vw[8]), _mm_mul_ps(_mm_loadu_ps(p + 1), vw[9]));
				row = _mm_add_ps(row, _mm_mul_ps(_mm_loadu_ps(p + 2), vw[10]));
				row = _mm_add_ps(row, _mm_mul_ps(_mm_loadu_ps(p + 3), vw[11]));
				sum = _mm_add_ps(sum, row);

				p = r3 + x - 1;
				row = _mm_add_ps(_mm_mul_ps(_mm_loadu_ps(p), vw[12]), _mm_mul_ps(_mm_loadu_ps(p + 1), vw[13]));
				row = _mm_add_ps(row, _mm_mul_ps(_mm_loadu_ps(p + 2), vw[14]));
				row = _mm_add_ps(row, _mm_mul_ps(_mm_loadu_ps(p + 3), vw[15]));
				sum = _mm_add_ps(sum, row);

				// Same as clampNegative(): a negative zero and a NaN stay as they are.
				_mm_storeu_ps(D + x, _mm_andnot_ps(_mm_cmplt_ps(sum, zero), sum));
			}
			for (; x <= W - 3; x++) {
				const float* p = r0 + x - 1;
				float sum = p[0] * w[0] + p[1] * w[1] + p[2] * w[2] + p[3] * w[3];
				p = r1 + x - 1;
				sum += p[0] * w[4] + p[1] * w[5] + p[2] * w[6] + p[3] * w[7];
				p = r2 + x - 1;
				sum += p[0] * w[8] + p[1] * w[9] + p[2] * w[10] + p[3] * w[11];
				p = r3 + x - 1;
				sum += p[0] * w[12] + p[1] * w[13] + p[2] * w[14] + p[3] * w[15];
				D[x] = clampNegative(sum);
			}
		}

		// The columns next to the left and right edge, or the whole row where the source rows leave the image.
		for (; x < W; x++) {
			D[x] = clampNegative(cubicBorderPixel(S0, sstep, W, H, x - 1, sy, w));
		}
	}
}


void CppUtil::CvAlign::smoothTemplate(const cv::Mat& templ, cv::Mat& smoothed)
{
	templ.convertTo(smoothed, CV_32F);
	GaussianBlur(smoothed, smoothed, Size(5, 5), 0, 0);
	return;
}


bool CppUtil::CvAlign::findTranslationECC(const cv::Mat& smoothedTemplate, const cv::Mat& image, int maxIters, double termEps,
	EccWork& work, float& transX, float& transY, double& ecc)
{
	// The statements follow cv::findTransformECC() of OpenCV 3.4.3 (modules/video/src/ecc.cpp) and keep its
	// names. What is left out, and why it cannot change the result:
	// - the coordinate grids: the translation model does not use them;
	// - smoothing and rescaling the mask of valid input pixels: a mask of all ones comes out as all ones, and
	//   the gradients times that mask are the gradients;
	// - the copy of the warped gradients into the jacobian: they are warped straight into it;
	// - the template statistics of an iteration whose warped mask is the mask of the iteration before.
	const Mat& templateFloat = smoothedTemplate;
	const int numberOfParameters = 2;
	const int numberOfIterations = maxIters;
	const double termination_eps = termEps;

	const int ws = templateFloat.cols;
	const int hs = templateFloat.rows;
	const int wd = image.cols;
	const int hd = image.rows;

	Mat& templateZM = work.templateZM;		// the (smoothed) zero-mean version of template
	Mat& imageFloat = work.imageFloat;		// the (smoothed) input image
	Mat& imageWarped = work.imageWarped;	// the warped zero-mean input image
	Mat& imageMask = work.imageMask;		// the final mask
	Mat& preMask = work.preMask;			// the valid pixels of the input image: all of them
	templateZM.create(hs, ws, CV_32F);
	imageFloat.create(hd, wd, CV_32F);
	imageWarped.create(hs, ws, CV_32F);
	imageMask.create(hs, ws, CV_8U);
	if (preMask.rows != hd || preMask.cols != wd || preMask.type() != CV_8U) {
		preMask = Mat::ones(hd, wd, CV_8U);
	}

	image.convertTo(imageFloat, imageFloat.type());
	GaussianBlur(imageFloat, imageFloat, Size(5, 5), 0, 0);

	// first order image derivatives (filter2D writes every pixel, so the images need no clearing)
	Mat& gradientX = work.gradientX;
	Mat& gradientY = work.gradientY;
	gradientX.create(hd, wd, CV_32FC1);
	gradientY.create(hd, wd, CV_32FC1);

	Matx13f dx(-0.5f, 0.0f, 0.5f);
	filter2D(imageFloat, gradientX, -1, dx);
	filter2D(imageFloat, gradientY, -1, dx.t());

	// The jacobian of a translation is the two warped gradient images side by side.
	Mat& jacobian = work.jacobian;
	jacobian.create(hs, ws*numberOfParameters, CV_32F);
	Mat gradientXWarped = jacobian.colRange(0, ws);
	Mat gradientYWarped = jacobian.colRange(ws, 2 * ws);

	Mat hessian = Mat(numberOfParameters, numberOfParameters, CV_32F);
	Mat hessianInv = Mat(numberOfParameters, numberOfParameters, CV_32F);
	Mat imageProjection = Mat(numberOfParameters, 1, CV_32F);
	Mat templateProjection = Mat(numberOfParameters, 1, CV_32F);
	Mat imageProjectionHessian = Mat(numberOfParameters, 1, CV_32F);
	Mat errorProjection = Mat(numberOfParameters, 1, CV_32F);

	Mat deltaP = Mat(numberOfParameters, 1, CV_32F);	// transformation parameter correction
	Mat& error = work.error;							// error as 2D matrix
	error.create(hs, ws, CV_32F);

	const int imageFlags = INTER_LINEAR + WARP_INVERSE_MAP;
	const int maskFlags = INTER_NEAREST + WARP_INVERSE_MAP;

	Mat map = Mat::eye(2, 3, CV_32F);

	// The warped mask is decided by the whole-pixel source position of every row and of the columns, as the
	// nearest-neighbour warp rounds them. While those stay the same, so do the mask, its pixel count and the
	// zero-mean template.
	vector<int> maskKey, lastKey;
	Scalar tmpMean, tmpStd;
	int maskCount = 0;

	// iteratively update map_matrix
	double rho = -1;
	double last_rho = -termination_eps;
	for (int i = 1; (i <= numberOfIterations) && (fabs(rho - last_rho) >= termination_eps); i++)
	{
		// warp-back portion of the inputImage and gradients to the coordinate space of the templateImage
		warpAffine(imageFloat, imageWarped, map, imageWarped.size(), imageFlags);
		warpAffine(gradientX, gradientXWarped, map, gradientXWarped.size(), imageFlags);
		warpAffine(gradientY, gradientYWarped, map, gradientYWarped.size(), imageFlags);

		const float* mapPtr = map.ptr<float>(0);
		const double m[6] = { mapPtr[0], mapPtr[1], mapPtr[2], mapPtr[3], mapPtr[4], mapPtr[5] };
		maskKey.resize(hs + 1);
		for (int y = 0; y < hs; y++) {
			maskKey[y] = (saturate_cast<int>((m[4] * y + m[5]) * 1024) + 512) >> 10;
		}
		maskKey[hs] = (saturate_cast<int>((m[1] * 0 + m[2]) * 1024) + 512) >> 10;
		const bool sameMask = (maskKey == lastKey);
		lastKey = maskKey;

		if (!sameMask) {
			warpAffine(preMask, imageMask, map, imageMask.size(), maskFlags);
		}

		Scalar imgMean, imgStd;
		meanStdDev(imageWarped, imgMean, imgStd, imageMask);
		if (!sameMask) {
			meanStdDev(templateFloat, tmpMean, tmpStd, imageMask);
		}

		subtract(imageWarped, imgMean, imageWarped, imageMask);	// zero-mean input
		if (!sameMask) {
			templateZM = Mat::zeros(templateZM.rows, templateZM.cols, templateZM.type());
			subtract(templateFloat, tmpMean, templateZM, imageMask);	// zero-mean template
			maskCount = countNonZero(imageMask);
		}

		const double tmpNorm = std::sqrt(maskCount*(tmpStd.val[0])*(tmpStd.val[0]));
		const double imgNorm = std::sqrt(maskCount*(imgStd.val[0])*(imgStd.val[0]));

		// calculate Hessian and its inverse
		projectOntoJacobian(jacobian, jacobian, hessian);

		hessianInv = hessian.inv();

		const double correlation = templateZM.dot(imageWarped);

		// calculate enhanced correlation coefficient (ECC)->rho
		last_rho = rho;
		rho = correlation / (imgNorm*tmpNorm);
		if (cvIsNaN(rho)) {
			return false;
		}

		// project images into jacobian
		projectOntoJacobian(jacobian, imageWarped, imageProjection);
		projectOntoJacobian(jacobian, templateZM, templateProjection);

		// calculate the parameter lambda to account for illumination variation
		imageProjectionHessian = hessianInv*imageProjection;
		const double lambda_n = (imgNorm*imgNorm) - imageProjection.dot(imageProjectionHessian);
		const double lambda_d = correlation - templateProjection.dot(imageProjectionHessian);
		if (lambda_d <= 0.0) {
			// The correlation is going to be minimized: the images may be uncorrelated or non-overlapped.
			return false;
		}
		const double lambda = (lambda_n / lambda_d);

		// estimate the update step delta_p
		error = lambda*templateZM - imageWarped;
		projectOntoJacobian(jacobian, error, errorProjection);
		deltaP = hessianInv * errorProjection;

		// update warping matrix
		float* mapUpdate = map.ptr<float>(0);
		const float* updatePtr = deltaP.ptr<float>(0);
		mapUpdate[2] += updatePtr[0];
		mapUpdate[5] += updatePtr[1];
	}

	transX = map.at<float>(0, 2);
	transY = map.at<float>(1, 2);
	ecc = rho;
	return true;
}


bool CppUtil::CvAlign::shiftRowsCubic(const cv::Mat& src, cv::Mat& dst, float transY)
{
	const int W = src.cols;
	const int H = src.rows;
	if (src.type() != CV_32FC1 || src.empty() || W >= SHRT_MAX || H >= SHRT_MAX) {
		return false;
	}
	if (dst.data == src.data) {
		dst = Mat();
	}
	dst.create(H, W, CV_32FC1);

	const CubicWeights& weights = cubicWeights();
	const float* S0 = src.ptr<float>(0);
	const size_t sstep = src.step / sizeof(float);

	for (int y = 0; y < H; y++) {
		// The source position of the row as cv::warpAffine() computes it: fixed point with 10 fraction bits,
		// rounded to 1/32 pixel.
		const int Y0 = saturate_cast<int>(((double)y + transY) * 1024) + 16;
		const int Y = Y0 >> SHIFT_BITS;
		const int sy = saturate_cast<short>(Y >> SHIFT_BITS) - 1;
		cubicShiftRow(S0, sstep, W, H, sy, weights.tab[Y & (SHIFT_STEPS - 1)], dst.ptr<float>(y));
	}
	return true;
}
