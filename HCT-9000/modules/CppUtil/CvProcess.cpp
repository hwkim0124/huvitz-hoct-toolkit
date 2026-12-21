#include "stdafx.h"
#include "CvProcess.h"
#include "CvImage.h"
#include "CvAlign.h"


#include "CppUtil2.h"

using namespace CppUtil;
using namespace cv;
using namespace std;


namespace
{
	// Rows of an angio B-scan, from the top, that its axial shift is estimated on.
	const int ANGIO_ALIGN_ROWS = 512;

	// Buffers of the angio alignment, kept from image to image. A copy of a CvProcess starts with buffers of
	// its own, so that two objects never write to the same ones.
	struct AngioAlignWork
	{
		CvAlign::EccWork ecc;
		cv::Mat reference;		// smoothed rows of the reference image
		cv::Mat shifted;		// where the next aligned image is written to

		AngioAlignWork() {}
		AngioAlignWork(const AngioAlignWork&) {}
		AngioAlignWork& operator=(const AngioAlignWork&) { return *this; }
	};
}


struct CvProcess::CvProcessImpl
{
	cv::Mat matSum;
	cv::Mat matBase;
	cv::Mat matMask;
	int countOfSum;

	AngioAlignWork angio;

	CvProcessImpl()
	{
	}

	bool setAngioReference(const cv::Mat& matRef);
	bool alignAngioImage(int lineIdx, int imageIdx, const cv::Mat& matRef, CvImage& imgRegist, int numIters, double termEps, double ccLimit);
};


CvProcess::CvProcess() :
	d_ptr(make_unique<CvProcessImpl>())
{
}


CvProcess::~CvProcess() = default;
CppUtil::CvProcess::CvProcess(CvProcess && rhs) = default;
CvProcess & CppUtil::CvProcess::operator=(CvProcess && rhs) = default;


CppUtil::CvProcess::CvProcess(const CvProcess & rhs)
	: d_ptr(make_unique<CvProcessImpl>(*rhs.d_ptr))
{
}


CvProcess & CppUtil::CvProcess::operator=(const CvProcess & rhs)
{
	*d_ptr = *rhs.d_ptr;
	return *this;
}


bool CppUtil::CvProcess::startAveraging(CvImage & image)
{
	if (image.isEmpty()) {
		getImpl().countOfSum = 0;
		return false;
	}

	getImpl().matBase = image.getCvMat().clone();
	getImpl().matMask = Mat(image.getHeight(), image.getWidth(), CV_32SC1, Scalar(1));

	getImpl().matSum = Mat(image.getHeight(), image.getWidth(), CV_32SC1, Scalar(0));
	
	Mat matSrc;
	getImpl().matBase.convertTo(matSrc, CV_32SC1);
	getImpl().matSum += matSrc;

	getImpl().countOfSum = 1;
	return true;
}


bool CppUtil::CvProcess::insertAveraging(CvImage & image, double ccLimit, int numIters, double termEps)
{
	if (image.isEmpty()) {
		return false;
	}

	Mat matWarp = Mat::eye(2, 3, CV_32F);
	const int motionType = MOTION_EUCLIDEAN; // MOTION_AFFINE; // MOTION_TRANSLATION;// MOTION_EUCLIDEAN;

	TermCriteria criteria(TermCriteria::COUNT + TermCriteria::EPS, numIters, termEps);

	try {
		Mat matSrc = image.getCvMat();
		Mat matDst;
		double cc = findTransformECC(getImpl().matBase, matSrc, matWarp, motionType, criteria);

		LogD() << "Transform ecc: " << cc << ", limit: " << ccLimit << ", countOfSum: " << getImpl().countOfSum;

		if (cc > ccLimit) {
			warpAffine(matSrc, matDst, matWarp, matSrc.size(), INTER_LINEAR | WARP_INVERSE_MAP);
			Mat mat32s;
			matDst.convertTo(mat32s, CV_32SC1);
			//cv::add(getImpl().matSum, mat32s, getImpl().matSum);
			getImpl().matSum += mat32s;

			Mat matCnt;
			matCnt = cv::min(mat32s, 1);
			//matCnt.convertTo(mat32s, CV_32SC1);
			//getImpl().matMask += matCnt;
			//cv::add(getImpl().matMask, matCnt, getImpl().matMask);
			getImpl().matMask += matCnt;
			getImpl().countOfSum++;
			return true;
		}
	}
	catch (...) {
	}
	return false;
}


int CppUtil::CvProcess::closeAveraging(CvImage & image)
{
	if (getImpl().countOfSum > 1) {
		getImpl().matSum /= getImpl().matMask;
	}
	getImpl().matSum.convertTo(image.getCvMat(), CV_8UC1);
	return getImpl().countOfSum;
}


bool CppUtil::CvProcess::registerAngioImages(int lineIdx, int imageIdx, CvImage & imgRefer, CvImage & imgRegist, int numIters, double termEps, double ccLimit)
{
	try {
		Mat matRef = imgRefer.getCvMat();
		if (getImpl().setAngioReference(matRef)) {
			if (getImpl().alignAngioImage(lineIdx, imageIdx, matRef, imgRegist, numIters, termEps, ccLimit)) {
				return true;
			}
		}
	}
	catch (const std::exception &ex) {
		LogD() << ex.what() << std::endl;
	}
	LogD() << "Angio line: " << lineIdx << ", image: " << imageIdx << ", registration failed!";
	return false;
}


bool CppUtil::CvProcess::registerAngioRepeats(int lineIdx, std::vector<CvImage>& images, int numIters, double termEps, double ccLimit)
{
	if (images.size() < 2) {
		return true;
	}

	bool result = true;
	try {
		Mat matRef = images[0].getCvMat();
		bool refer = getImpl().setAngioReference(matRef);

		for (int j = 1; j < (int)images.size(); j++) {
			bool aligned = false;
			try {
				aligned = (refer && getImpl().alignAngioImage(lineIdx, j, matRef, images[j], numIters, termEps, ccLimit));
			}
			catch (const std::exception &ex) {
				LogD() << ex.what() << std::endl;
			}
			if (!aligned) {
				LogD() << "Angio line: " << lineIdx << ", image: " << j << ", registration failed!";
				result = false;
			}
		}
	}
	catch (const std::exception &ex) {
		LogD() << ex.what() << std::endl;
		LogD() << "Angio line: " << lineIdx << ", registration failed!";
		result = false;
	}
	return result;
}


bool CvProcess::CvProcessImpl::setAngioReference(const cv::Mat & matRef)
{
	// The images cv::findTransformECC() accepts, with the rows the shift is estimated on.
	if (matRef.rows < ANGIO_ALIGN_ROWS || matRef.cols < 1 || (matRef.type() != CV_8UC1 && matRef.type() != CV_32FC1)) {
		return false;
	}

	Rect roi(0, 0, matRef.cols, ANGIO_ALIGN_ROWS);
	CvAlign::smoothTemplate(matRef(roi), angio.reference);
	return true;
}


bool CvProcess::CvProcessImpl::alignAngioImage(int lineIdx, int imageIdx, const cv::Mat & matRef, CvImage & imgRegist, int numIters, double termEps, double ccLimit)
{
	Mat matSrc = imgRegist.getCvMat();
	if (matSrc.type() != matRef.type() || matSrc.rows < ANGIO_ALIGN_ROWS || matSrc.cols < matRef.cols) {
		return false;
	}

	Rect roi(0, 0, matRef.cols, ANGIO_ALIGN_ROWS);
	float transX = 0.0f, transY = 0.0f;
	double cc = 0.0;

	if (!CvAlign::findTranslationECC(angio.reference, matSrc(roi), numIters, termEps, angio.ecc, transX, transY, cc)) {
		LogD() << "Angio line: " << lineIdx << ", image: " << imageIdx << ", transform not converged!";
		return false;
	}
	// LogD() << "Angio line: " << lineIdx << ", image: " << imageIdx << ", transform cc: " << cc;

	if (transX != transX || transY != transY) {
		LogD() << "Angio line: " << lineIdx << ", image: " << imageIdx << ", transform failed as NaN!";
		return false;
	}

	if (cc < ccLimit) {
		LogD() << "Angio line: " << lineIdx << ", image: " << imageIdx << ", transform cc: " << cc << " is under the limit: " << ccLimit;
		// return false;
	}

	// The image is shifted along depth only: the lateral translation is ignored.
	// The shifted image is written to the buffer kept from the image before, and the buffer of the image it
	// replaces is kept for the next one, so no image is allocated per call. A buffer that something else still
	// refers to, or that OpenCV did not allocate, is not written to.
	Mat& matDst = angio.shifted;
	if (matDst.u == nullptr || matDst.u->refcount != 1) {
		matDst.release();
	}

	if (CvAlign::shiftRowsCubic(matSrc, matDst, transY)) {
		imgRegist.getCvMat() = matDst;
		matDst = matSrc;
	}
	else {
		Mat matWarp = Mat::eye(2, 3, CV_32F);
		matWarp.at<float>(1, 2) = transY;

		Mat matOut;
		warpAffine(matSrc, matOut, matWarp, matSrc.size(), INTER_CUBIC | WARP_INVERSE_MAP);
		matOut.setTo(0, matOut < 0);
		imgRegist.getCvMat() = matOut;
	}
	return true;
}


bool CppUtil::CvProcess::computeTranslation(CvImage& imgRefer, CvImage& imgImage, float& transX, float& transY, float& ecc, int numIters, double termEps, double ccLimit)
{
	Mat matWarp = Mat::eye(2, 3, CV_32F);
	const int motionType = MOTION_TRANSLATION;

	TermCriteria criteria(TermCriteria::COUNT + TermCriteria::EPS, numIters, termEps);

	int w = imgRefer.getWidth();
	int h = imgRefer.getHeight();
	Rect roi(0, 0, w, 512);

	Mat matRef = imgRefer.getCvMat();
	Mat matSrc = imgImage.getCvMat();

	transX = transY = ecc = 0.0f;

	try {
		double cc = findTransformECC(matRef(roi), matSrc(roi), matWarp, motionType, criteria);

		if (cv::sum(matWarp != matWarp)[0] > 0) {
			LogD() << "Transform failed as NaN!";
			return false;
		}

		transX = matWarp.at<float>(0, 2);
		transY = matWarp.at<float>(1, 2);
		ecc = (float)cc;
		return true;
	}
	catch (const std::exception& ex) {
		LogD() << ex.what() << std::endl;
	}
	return false;
}


CvProcess::CvProcessImpl & CppUtil::CvProcess::getImpl(void)
{
	return *d_ptr;
}
