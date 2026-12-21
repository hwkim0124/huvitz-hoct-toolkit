#include "stdafx.h"
#include "BoundaryILM.h"
#include "RetinaSegmenter.h"
#include "SegmImageOps.h"

#include "CppUtil2.h"
#include "RetSegm2.h"

using namespace SemtRetina;
using namespace RetSegm;
using namespace CppUtil;
using namespace std;
using namespace cv;


struct BoundaryILM::BoundaryILMImpl
{
	BoundaryILMImpl()
	{
	}
};


BoundaryILM::BoundaryILM(RetinaSegmenter* segm) :
	d_ptr(make_unique<BoundaryILMImpl>()), RetinaBoundary(segm)
{
}


SemtRetina::BoundaryILM::~BoundaryILM() = default;
SemtRetina::BoundaryILM::BoundaryILM(BoundaryILM&& rhs) = default;
BoundaryILM& SemtRetina::BoundaryILM::operator=(BoundaryILM&& rhs) = default;


bool SemtRetina::BoundaryILM::detectBoundary(void)
{
	if (!designPathConstraints()) {
		return false;
	}
	if (!prepareGradientMap()) {
		return false;
	}
	if (!preparePathCostMap()) {
		return false;
	}

	if (!searchPathMinCost()) {
		return false;
	}
	if (!smoothBoundaryILM()) {
		return false;
	}
	if (!resizeToMatchSource()) {
		return false;
	}
	return true;
}

bool SemtRetina::BoundaryILM::reconstructLayer(void)
{
	auto* segm = retinaSegmenter();
	auto* resa = segm->bscanResampler();
	auto* crta = segm->retinaSegmCriteria();
	auto* band = segm->retinaBandExtractor();

	auto* image = resa->imageSource();
	auto width = image->getWidth();
	auto height = image->getHeight();

	auto* bnfl = segm->boundaryNFL();
	auto nfls = bnfl->sourceYs();
	auto ilms = sourceYs();

	auto range = crta->getPathCostRangeDeltaILM();
	auto upps = std::vector<int>(width, 0);
	auto lows = std::vector<int>(width, 0);
	auto delt = std::vector<int>(width, range);

	const int UPPER_OFFS = crta->getLayerUpperSpaceMinILM();
	for (int i = 0; i < width; i++) {
		auto size = nfls[i] - ilms[i];
		auto offs = (int)(size * 0.5f);
		upps[i] = max(ilms[i] - UPPER_OFFS, 0);
		lows[i] = min(ilms[i] + offs, nfls[i]);
	}

	if (band->isNerveHeadRangeValid() && band->isNerveHeadDiscCupShaped()) {
		auto x1 = band->opticDiscMinX();
		auto x2 = band->opticDiscMaxX();
		range = crta->getPathDiscRangeDeltaILM();
		for (int x = x1; x <= x2; ++x) {
			auto size = nfls[x] - ilms[x];
			auto offs = (int)(size * 0.5f);
			upps[x] = max(ilms[x] - UPPER_OFFS*2, 0);
			lows[x] = min(ilms[x] + offs, nfls[x]);
			delt[x] = range;
		}
	}

	auto ret_x1 = band->retinaBeginX();
	auto ret_x2 = band->retinaEndX();
	for (int i = 0; i < ret_x1; i++) {
		delt[i] = 1;
	}
	for (int i = ret_x2 + 1; i < width; i++) {
		delt[i] = 1;
	}

	this->upperYs() = upps;
	this->lowerYs() = lows;
	this->deltaYs() = delt;

	auto* edge = resa->sourceRiseEdge();
	Mat rise = edge->getCvMatConst();
	rise.convertTo(this->pathCostMat(), CV_32F, -1.0);

	if (!searchPathMinCost()) {
		return false;
	}
	if (!smoothRefinedILM()) {
		return false;
	}
	return true;
}


bool SemtRetina::BoundaryILM::designPathConstraints(void)
{
	auto* segm = retinaSegmenter();
	auto* crta = segm->retinaSegmCriteria();
	auto* resa = segm->bscanResampler();

	// Sample image is used for limiting the search range from the intensity in detail.
	auto* image = resa->imageSample();
	const auto imgMat = image->getCvMatConst();
	auto width = image->getWidth();
	auto height = image->getHeight();

	auto* band = segm->retinaBandExtractor();
	auto inns = band->innerYsFull();
	auto outs = band->outerYsFull();

	auto moves = crta->getPathCostRangeDeltaILM();
	auto upps = std::vector<int>(width, 0);
	auto lows = std::vector<int>(width, 0);
	auto delt = std::vector<int>(width, moves);

	for (int i = 0; i < width; i++) {
		upps[i] = inns[i];
		lows[i] = outs[i];
	}

	auto ret_x1 = band->retinaBeginX();
	auto ret_x2 = band->retinaEndX();
	for (int i = 0; i < ret_x1; i++) {
		delt[i] = 1;
	}
	for (int i = ret_x2 + 1; i < width; i++) {
		delt[i] = 1;
	}

	const float THRESH_MIN = 45.0f;
	const int LOWER_MARGIN = crta->getPathDownwardMarginILM();

	// The downward search range is limited by the intensity and the superficial probability. 
	auto col_means = image->columnMeans();
	auto img_stdev = image->imageStdev();

	auto* pipe = segm->retinaInferPipeline();
	auto* clss = pipe->classIndices();

	for (int x = 0; x < width; x++) {
		auto y1 = upps[x];
		auto y2 = lows[x];

		auto thresh = col_means[x] + img_stdev * 2.0f;
		thresh = max(thresh, THRESH_MIN);

		int lim_y1 = -1;
		int lim_y2 = -1;

		// Limit the downward search range by the intensity. 
		for (int y = y1; y <= y2; y++) {
			auto val = imgMat.at<uchar>(y, x);
			if (val >= thresh) {
				lim_y1 = min(y2, y + LOWER_MARGIN);
				break;
			}
		}
		// Also, check the superficial probability.
		for (int y = y1; y <= y2; y++) {
			auto idx = y * width + x;
			if (clss[idx] == CLASS_RNFL) {
				lim_y2 = y;
			}
		}

		if (lim_y1 >= 0 && lim_y2 >= 0) {
			lows[x] = max(lim_y1, lim_y2);
		}
		else if (lim_y1 >= 0) {
			lows[x] = lim_y1;
		}
		else if (lim_y2 >= 0) {
			lows[x] = lim_y2;
		}
	}

	// Expand the search range within the optic disc region, especially when the disc is cup-shaped.
	if (band->isNerveHeadRangeValid() && band->isNerveHeadDiscCupShaped()) {
		auto x1 = band->opticDiscMinX();
		auto x2 = band->opticDiscMaxX();
		auto min_upp = *std::min_element(upps.begin(), upps.end());

		moves = crta->getPathDiscRangeDeltaILM();
		for (int x = x1; x <= x2; ++x) {
			upps[x] = min_upp;
			delt[x] = moves;
		}
	}

	const int WINDOW_SIZE = crta->getPathSmoothWindowILM();
	const int DEGREE = 1;
	auto upp2 = CppUtil::SgFilter::smoothInts(upps, WINDOW_SIZE, DEGREE);
	auto low2 = CppUtil::SgFilter::smoothInts(lows, WINDOW_SIZE, DEGREE);
	auto del2 = CppUtil::SgFilter::smoothInts(delt, WINDOW_SIZE, DEGREE);
	transform(begin(upp2), end(upp2), begin(upp2), [=](int elm) { return min(max(elm, 0), height - 1); });
	transform(begin(low2), end(low2), begin(low2), [=](int elm) { return min(max(elm, 0), height - 1); });

	this->upperYs() = upp2;
	this->lowerYs() = low2;
	this->deltaYs() = del2;
	return true;
}


bool SemtRetina::BoundaryILM::prepareGradientMap(void)
{
	auto* segm = retinaSegmenter();
	auto* crta = segm->retinaSegmCriteria();
	auto* resa = segm->bscanResampler();
	auto* image = resa->imageCoarse();

	const int KERNEL_ROWS = crta->getGradientKernelRowsILM();
	const int KERNEL_COLS = crta->getGradientKernelColsILM();

	Mat matSrc = image->getCvMatConst();
	// The kernel is constant along each row, so it is applied as a row sum and a column filter.
	Mat kernelX = Mat::ones(1, KERNEL_COLS, CV_32F);
	Mat kernelY = Mat::zeros(KERNEL_ROWS, 1, CV_32F);
	kernelY.rowRange(0, KERNEL_ROWS / 2).setTo(-1.0f);
	kernelY.rowRange(KERNEL_ROWS / 2 + 1, KERNEL_ROWS).setTo(1.0f);

	// Normalized gradient map by the intensity image.
	{
		auto mean = image->imageMean();
		auto stdv = image->imageStdev();
		int gmax = (int)(mean + stdv * 2.0f);
		Mat matDst, matGrad, matOut;

		cv::copyMakeBorder(matSrc, matDst, 9, 9, 0, 0, cv::BORDER_CONSTANT, mean);
		clampAbove(matDst, saturate_cast<uchar>(gmax));
		cv::sepFilter2D(matDst, matGrad, CV_32F, kernelX, kernelY, Point(-1, -1), 0.0, cv::BORDER_REFLECT);
		matOut = matGrad(cv::Rect(0, 9, matGrad.cols, matGrad.rows - 18));

		clampBelow(matOut, 0.0f);
		cv::normalize(matOut, matOut, 0.0, 1.0, cv::NORM_MINMAX);
		this->pathEdgeMat() = matOut;
	}

	// Normalized probability map by the superficial layer probability.
	{
		auto* pipe = segm->retinaInferPipeline();
		auto* p_rnfl = pipe->probMapRnfl();

		auto width = pipe->probMapWidth();
		auto height = pipe->probMapHeight();

		// Read-only view of the pipeline's probability map.
		Mat matProb(height, width, CV_32F, const_cast<float*>(p_rnfl));
		matProb.copyTo(this->pathProbMat());
	}
	return true;
}


bool SemtRetina::BoundaryILM::preparePathCostMap(void)
{
	auto* segm = retinaSegmenter();
	auto* crta = segm->retinaSegmCriteria();
	auto* resa = segm->bscanResampler();
	auto* image = resa->imageCoarse();

	auto* band = segm->retinaBandExtractor();
	auto* pipe = segm->retinaInferPipeline();
	auto* head = pipe->probMapDiscHead();

	auto width = pipe->probMapWidth();
	auto height = pipe->probMapHeight();
	auto N = width * height;

	Mat& matEdge = this->pathEdgeMat();
	Mat& matProb = this->pathProbMat();

	float* p_prob = matProb.ptr<float>(0);
	float* p_edge = matEdge.ptr<float>(0);

	// Within optic disc region, the gradient derived from the intensity image
	// should be added to the path cost. 
	if (band->isNerveHeadRangeValid() && band->isNerveHeadDiscCupShaped()) {
		auto x1 = band->opticDiscMinX();
		auto x2 = band->opticDiscMaxX();
		auto upps = this->upperYs();
		auto lows = this->lowerYs();

		for (int x = x1; x <= x2; ++x) {
			for (int y = upps[x]; y < lows[x]; ++y) {
				auto idx = y * width + x;
				// p_prob[idx] = 0.5f;
				p_prob[idx] = max(p_prob[idx], head[idx]);
			}
		}
	}

	Mat matCost;
	// cv::add(matProb, matEdge, matCost);
	cv::multiply(matProb, matEdge, matCost);
	matCost *= -1.0f;
	this->pathCostMat() = matCost;
	return true;
}


bool SemtRetina::BoundaryILM::smoothBoundaryILM(void)
{
	auto* segm = retinaSegmenter();
	auto* crta = segm->retinaSegmCriteria();
	auto* resa = segm->bscanResampler();
	auto* image = resa->imageCoarse();

	auto width = image->getWidth();
	auto height = image->getHeight();
	auto path = this->optimalPath();

	auto* band = segm->retinaBandExtractor();
	auto outs = band->outerYsFull();

	const int WINDOW_SIZE1 = crta->getLayerSmoothWindowILM(true);
	const int WINDOW_SIZE2 = crta->getLayerSmoothWindowILM(false);
	const int DEGREE = 1;

	auto filt = CppUtil::SgFilter::smoothInts(path, WINDOW_SIZE1, DEGREE);
	auto curv = CppUtil::SgFilter::smoothInts(path, WINDOW_SIZE2, DEGREE);

	const int TOP_MARGIN = crta->getPathTopOverMarginILM();
	int ret_x1 = width / 4;
	int ret_x2 = (width * 3) / 4;
	bool overed = false;
	for (int x = 0; x < ret_x1; x++) {
		if (path[x] <= TOP_MARGIN) {
			for (int k = 0; k <= x; k++) {
				path[k] = curv[k];
			}
			overed = true;
			break;
		}
	}
	for (int x = width - 1; x >= ret_x2; x--) {
		if (path[x] <= TOP_MARGIN) {
			for (int k = width - 1; k >= x; k--) {
				path[k] = curv[k];
			}
			overed = true;
			break;
		}
	}

	if (overed) {
		filt = CppUtil::SgFilter::smoothInts(path, WINDOW_SIZE1, DEGREE);
	}

	if (resa->sampleScaleRatioY() < 1.0f) {
		transform(begin(filt), end(filt), begin(filt), [=](int elm) { return min(max(elm + 1, 0), height - 1); });
	}
	
	transform(cbegin(filt), cend(filt), cbegin(outs), begin(filt), [=](int elem1, int elem2) { return min(elem1, elem2); });
	transform(begin(filt), end(filt), begin(filt), [=](int elm) { return min(max(elm, 0), height - 1); });

	this->sampleYs() = filt;
	return true;
}


bool SemtRetina::BoundaryILM::smoothRefinedILM(void)
{
	auto* segm = retinaSegmenter();
	auto* crta = segm->retinaSegmCriteria();
	auto* band = segm->retinaBandExtractor();
	auto* resa = segm->bscanResampler();

	auto* image = resa->imageSource();
	auto width = image->getWidth();
	auto height = image->getHeight();

	auto* bnfl = segm->boundaryNFL();
	auto nfls = bnfl->sourceYs();
	auto path = this->optimalPath();
	// transform(begin(path), end(path), begin(path), [=](int elm) { return elm + 1; });

	const int WINDOW_SIZE1 = crta->getLayerSmoothWindowILM(true);
	const int WINDOW_SIZE2 = crta->getLayerSmoothWindowILM(false);
	const int DEGREE = 1;

	auto filt = CppUtil::SgFilter::smoothInts(path, WINDOW_SIZE1, DEGREE);
	auto curv = CppUtil::SgFilter::smoothInts(path, WINDOW_SIZE2, DEGREE);

	const int TOP_MARGIN = crta->getPathTopOverMarginILM();
	int ret_x1 = width / 4;
	int ret_x2 = (width * 3) / 4;
	bool overed = false;
	for (int x = 0; x < ret_x1; x++) {
		if (path[x] <= TOP_MARGIN) {
			for (int k = 0; k <= x; k++) {
				path[k] = curv[k];
			}
			overed = true;
			break;
		}
	}
	for (int x = width - 1; x >= ret_x2; x--) {
		if (path[x] <= TOP_MARGIN) {
			for (int k = width - 1; k >= x; k--) {
				path[k] = curv[k];
			}
			overed = true;
			break;
		}
	}

	if (overed) {
		filt = CppUtil::SgFilter::smoothInts(path, WINDOW_SIZE1, DEGREE);
	}

	transform(cbegin(filt), cend(filt), cbegin(nfls), begin(filt), [=](int elem1, int elem2) { return min(elem1, elem2); });
	transform(begin(filt), end(filt), begin(filt), [=](int elm) { return min(max(elm, 0), height - 1); });

	this->sourceYs() = filt;
	return true;
}


bool SemtRetina::BoundaryILM::resizeToMatchSource(void)
{
	auto* segm = retinaSegmenter();
	auto* resa = segm->bscanResampler();

	auto src_w = resa->sampleWidth();
	auto src_h = resa->sampleHeight();
	auto dst_w = resa->sourceWidth();
	auto dst_h = resa->sourceHeight();

	auto path = this->sampleYs();
	auto outs = std::vector<int>(dst_w, -1);
	if (!resizeBoundaryPath(path, src_w, src_h, dst_w, dst_h, outs)) {
		return false;
	}

	this->sourceYs() = outs;
	return true;
}

BoundaryILM::BoundaryILMImpl& SemtRetina::BoundaryILM::impl(void) const
{
	return *d_ptr;
}