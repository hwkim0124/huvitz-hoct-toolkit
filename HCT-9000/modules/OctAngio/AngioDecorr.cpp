#include "stdafx.h"
#include "AngioDecorr.h"
#include "AngioLayers.h"
#include "AngioLayout.h"
#include "AngioData.h"
#include "AngioSignals.h"
#include "CppUtil2.h"

#include <ppl.h>

using namespace CppUtil;
using namespace OctAngio;
using namespace std;
using namespace cv;

#include <iterator>
#include <algorithm>
#include <numeric>
#include <vector>

#include <boost\range\combine.hpp>
#include <boost\range\irange.hpp>


namespace
{
	// std::pow(x, 2.0f) as one plain call. When std::pow sits in a simple loop the compiler swaps in its 
	// vector version, which rounds some values differently and so changes the angiogram. 
	__declspec(noinline) float squareByPow(float x)
	{
		return std::pow(x, 2.0f);
	}


	// For each column of a B-scan, the largest axial average of avgSize rows, centered between the upper and lower 
	// layer. Rows without avgSize rows around them, at the image border, do not count. 
	// Neighbouring columns are done together: their values lie side by side in memory, and the compiler can add them 
	// up several at a time. The rows are still added from the top, so that the sums are rounded in the same way.
	void projectAxialAverages(const float* decorr, const float* differ, const int* uppers, const int* lowers, 
								int points, int height, int avgSize, float* decorrMax, float* differMax)
	{
		constexpr int BLOCK_SIZE = 16;

		for (int c = 0; c < points; c++) {
			decorrMax[c] = 0.0f;
			differMax[c] = 0.0f;
		}
		if (avgSize <= 0) {
			return;
		}

		for (int start = 0; start < points; start += BLOCK_SIZE) {
			const int size = min(BLOCK_SIZE, points - start);

			int y1[BLOCK_SIZE], y2[BLOCK_SIZE];
			int rowMin = height - 1;
			int rowMax = 0;
			for (int i = 0; i < size; i++) {
				y1[i] = min(max(uppers[start + i], 0), height - 1);
				y2[i] = min(max(lowers[start + i], 0), height - 1);
				rowMin = min(rowMin, y1[i]);
				rowMax = max(rowMax, y2[i]);
			}

			float dcMax[BLOCK_SIZE] = { 0.0f };
			float dfMax[BLOCK_SIZE] = { 0.0f };

			for (int r = rowMin; r <= rowMax; r++) {
				const int w1 = max(r - avgSize / 2, 0);
				const int w2 = min(r + avgSize / 2, height - 1);
				if ((w2 - w1 + 1) != avgSize) {
					continue;
				}

				float dcSum[BLOCK_SIZE] = { 0.0f };
				float dfSum[BLOCK_SIZE] = { 0.0f };

				for (int t = w1; t <= w2; t++) {
					const float* dc = decorr + t * points + start;
					const float* df = differ + t * points + start;

					if (size == BLOCK_SIZE) {
						// Fixed counts, for the compiler.
						for (int i = 0; i < BLOCK_SIZE; i++) {
							dcSum[i] += dc[i];
						}
						for (int i = 0; i < BLOCK_SIZE; i++) {
							dfSum[i] += df[i];
						}
					}
					else {
						for (int i = 0; i < size; i++) {
							dcSum[i] += dc[i];
							dfSum[i] += df[i];
						}
					}
				}

				for (int i = 0; i < size; i++) {
					if (r >= y1[i] && r <= y2[i]) {
						dcMax[i] = max(dcSum[i], dcMax[i]);
						dfMax[i] = max(dfSum[i], dfMax[i]);
					}
				}
			}

			// The largest sum has the largest average.
			for (int i = 0; i < size; i++) {
				decorrMax[start + i] = dcMax[i] / avgSize;
				differMax[start + i] = dfMax[i] / avgSize;
			}
		}
	}


	// The columns of a B-scan within a slab, and the ratios that reduce some of their rows.
	struct SlabColumns
	{
		vector<int> uppers;			// First and last row of the slab, inside the image. 
		vector<int> lowers;
		vector<int> shadeRows;		// From this row on, values are multiplied by shadeRatios.
		vector<float> shadeRatios;
		vector<int> foveaRows;		// Down to this row, values are multiplied by foveaRatios.
		vector<float> foveaRatios;
	};


	// For each column of a B-scan, the largest axial average of avgSize rows in the slab, and the row it was found in 
	// (the lowest one if there are several, -1 if none). Unlike in projectAxialAverages(), the rows outside the slab are 
	// left out of an average, so that it has fewer rows near the upper and lower layer.
	// If decorrList is given, it gets all decorrelation averages, those of column c starting at listStarts[c].
	void projectSlabAverages(const float* decorr, const float* differ, const SlabColumns& slab, int points, int height, 
								int avgSize, float* decorrMax, float* differMax, int* maxRows, 
								float* decorrList, const int* listStarts)
	{
		constexpr int BLOCK_SIZE = 16;
		const int half = max(avgSize / 2, 0);

		vector<float> decorrRows((height + half * 2) * BLOCK_SIZE);
		vector<float> differRows((height + half * 2) * BLOCK_SIZE);

		for (int start = 0; start < points; start += BLOCK_SIZE) {
			const int size = min(BLOCK_SIZE, points - start);
			const int* y1 = &slab.uppers[start];
			const int* y2 = &slab.lowers[start];

			int rowMin = height;
			int rowMax = -1;
			for (int i = 0; i < size; i++) {
				if (y1[i] <= y2[i]) {
					rowMin = min(rowMin, y1[i]);
					rowMax = max(rowMax, y2[i]);
				}
			}

			// Copy the slab of these columns, with zeros outside the range of each column and half a window of zeros 
			// above and below. So the same rows can be added for all columns: the zeros do not change the sums. 
			const int rows = max(rowMax - rowMin + 1, 0);
			std::fill_n(decorrRows.begin(), (rows + half * 2) * BLOCK_SIZE, 0.0f);
			std::fill_n(differRows.begin(), (rows + half * 2) * BLOCK_SIZE, 0.0f);

			for (int r = rowMin; r <= rowMax; r++) {
				const float* dcFrom = decorr + r * points + start;
				const float* dfFrom = differ + r * points + start;
				float* dcTo = &decorrRows[(r - rowMin + half) * BLOCK_SIZE];
				float* dfTo = &differRows[(r - rowMin + half) * BLOCK_SIZE];

				for (int i = 0; i < size; i++) {
					if (r >= y1[i] && r <= y2[i]) {
						dcTo[i] = dcFrom[i];
						dfTo[i] = dfFrom[i];
					}
				}
			}

			float dcMax[BLOCK_SIZE] = { 0.0f };
			float dfMax[BLOCK_SIZE] = { 0.0f };
			int dcRow[BLOCK_SIZE];
			std::fill_n(dcRow, BLOCK_SIZE, -1);

			for (int r = rowMin; r <= rowMax; r++) {
				float dcSum[BLOCK_SIZE] = { 0.0f };
				float dfSum[BLOCK_SIZE] = { 0.0f };

				// Added from the top, so that the sums are rounded in the same way as column by column. 
				const float* dc = &decorrRows[(r - rowMin) * BLOCK_SIZE];
				const float* df = &differRows[(r - rowMin) * BLOCK_SIZE];
				for (int t = 0; t <= half * 2; t++) {
					for (int i = 0; i < BLOCK_SIZE; i++) {
						dcSum[i] += dc[i];
					}
					for (int i = 0; i < BLOCK_SIZE; i++) {
						dfSum[i] += df[i];
					}
					dc += BLOCK_SIZE;
					df += BLOCK_SIZE;
				}

				for (int i = 0; i < size; i++) {
					if (r < y1[i] || r > y2[i]) {
						continue;
					}

					const int c = start + i;
					const int count = min(r + half, y2[i]) - max(r - half, y1[i]) + 1;
					float dcval = dcSum[i] / count;
					float dfval = dfSum[i] / count;

					if (r >= slab.shadeRows[c]) {
						dcval = dcval * slab.shadeRatios[c];
						dfval = dfval * slab.shadeRatios[c];
					}
					if (r <= slab.foveaRows[c]) {
						dcval = dcval * slab.foveaRatios[c];
						dfval = dfval * slab.foveaRatios[c];
					}

					if (dcMax[i] <= dcval) {
						dcRow[i] = r;
					}
					dcMax[i] = max(dcval, dcMax[i]);
					dfMax[i] = max(dfval, dfMax[i]);

					if (decorrList != nullptr) {
						decorrList[listStarts[c] + r - y1[i]] = dcval;
					}
				}
			}

			for (int i = 0; i < size; i++) {
				decorrMax[start + i] = dcMax[i];
				differMax[start + i] = dfMax[i];
				maxRows[start + i] = dcRow[i];
			}
		}
	}
}


struct AngioDecorr::AngioDecorrImpl
{
	vector<CvImage> decorrelations;
	vector<CvImage> differentials;
	vector<CvImage> intensities;
	vector<CvImage> differWeights;

	vector<float> decorrProjection;
	vector<float> decorrProjectionMax;
	vector<float> differProjection;
	vector<float> intensProjection;

	vector<float> decorrAngiogram;
	vector<float> differAngiogram;
	vector<float> outputAngiogram;
	vector<float> offsetProjection;

	vector<float> decorrProjectionMask;
	vector<float> differProjectionMask;

	vector<vector<float>> bscanDecorrLists;
	vector<vector<float>> bscanIntensLists;
	vector<float> bscanDecorrMeans;
	vector<float> bscanDecorrStdevs;
	vector<float> bscanDecorrMaxVals;
	vector<float> bscanIntensMeans;
	vector<float> bscanIntensStdevs;
	vector<float> bscanIntensMaxVals;

	vector<float> bscanMotionTransX;
	vector<float> bscanMotionTransY;
	vector<float> bscanMotionEccVal;

	float decorrMean = 0.0f;
	float decorrStdev = 0.0f;
	float decorrMaxVal = 0.0f;
	float intensMean = 0.0f;
	float intensStdev = 0.0f;
	float intensMaxVal = 0.0f;
	float differMean = 0.0f;
	float differStdev = 0.0f;
	float differMaxVal = 0.0f;

	float lowerThreshold = 0.0f;
	float upperThreshold = 2500.0f;
	float backgroundThreshold = 0.0f;
	float backgroundMean = 0.0f;
	float backgroundStdev = 0.0f;

	vector<float> bgThresholds;
	vector<float> bgMeans;
	vector<float> bgStdDevs;

	vector<float> amplitMeans;
	vector<float> amplitStdevs;
	vector<float> amplitThresholds;
	vector<float> layerThreshold1;
	vector<float> layerThreshold2;
	vector<float> layerThreshold3;
	int projectWidth = 0;
	int projectHeight = 0;

	AngioDecorrImpl() {

	};
};

AngioDecorr::AngioDecorr()
	: d_ptr(make_unique<AngioDecorrImpl>())
{
}


AngioDecorr::~AngioDecorr()
{
	// Destructor should be defined for unique_ptr to delete AngioDecorrImpl as an incomplete type.
}


OctAngio::AngioDecorr::AngioDecorr(AngioDecorr && rhs) = default;
AngioDecorr & OctAngio::AngioDecorr::operator=(AngioDecorr && rhs) = default;



auto OctAngio::AngioDecorr::estimateThreshold(const AngioLayout & layout, const AngioData & data, const AngioLayers & layers) -> bool
{
	auto lines = layout.numberOfLines();
	getImpl().amplitMeans = vector<float>(lines, 0.0f);
	getImpl().amplitStdevs = vector<float>(lines, 0.0f);
	getImpl().amplitThresholds = vector<float>(lines, 0.0f);

	/*
	LayerArrays ilms = layers.getUpperLayers(OcularLayerType::ILM);
	LayerArrays nfls = layers.getUpperLayers(OcularLayerType::NFL);
	LayerArrays ioss = layers.getUpperLayers(OcularLayerType::IOS);
	LayerArrays brms = layers.getLowerLayers(OcularLayerType::BRM);

	getImpl().layerThreshold1 = vector<float>(lines, 0.0f);
	getImpl().layerThreshold2 = vector<float>(lines, 0.0f);
	getImpl().layerThreshold3 = vector<float>(lines, 0.0f);
	*/

	auto n_workers = std::thread::hardware_concurrency();
	std::vector<std::vector<int>> tasks(n_workers);

	for (int i = 0; i < lines; i++) {
		int k = i % n_workers;
		tasks[k].push_back(i);
	}

	std::vector<std::thread> workers;
	for (unsigned int k = 0; k < n_workers; k++) {
		if (tasks[k].size() > 0) {
			workers.push_back(std::thread([tasks, k, &layout, &data, this]()
			{
				auto width = data.getAmplitudes()[0][0].getWidth();
				auto height = data.getAmplitudes()[0][0].getHeight();

				for (int line_idx : tasks[k]) {
					auto& amplit = data.getAmplitudes()[line_idx][0];
					auto p_buff = (const float*)amplit.getBitsData();

					/*
					auto vec1 = vector<float>();
					auto vec2 = vector<float>();
					auto vec3 = vector<float>();
					for (int x = 0; x < width; x++) {
						auto ilm = min(max(ilms[line_idx][x], 0), height - 1);
						auto nfl = min(max(nfls[line_idx][x], 0), height - 1);
						auto ios = min(max(ioss[line_idx][x], 0), height - 1);
						auto brm = min(max(brms[line_idx][x], 0), height - 1);
						auto chr = min(brm + ANGIO_BRM_TO_CHOROID_HEIGHT, height - 1);

						for (int y = 0; y < height; y++) {
							auto val = p_buff[y*width + x]; 
							if (y >= ilm && y <= ios) {	// Inner retina
								vec1.push_back(val);
							}
							if (y >= ios && y <= chr) {	// Outer retina
								vec2.push_back(val);
							}
							if (y >= ilm && y <= chr) { // Total retina
								vec3.push_back(val);
							}
						}
					}

					float mean1 = accumulate(vec1.begin(), vec1.end(), 0) / (vec1.size() + 1);
					float mean2 = accumulate(vec2.begin(), vec2.end(), 0) / (vec2.size() + 1);
					float mean3 = accumulate(vec3.begin(), vec3.end(), 0) / (vec3.size() + 1);
					
					float diff1 = 0.0f, diff2 = 0.0f, diff3 = 0.0f;
					for (auto elem : vec1) {
						diff1 += (elem - mean1) * (elem - mean1);
					}
					for (auto elem : vec2) {
						diff2 += (elem - mean2) * (elem - mean2);
					}
					for (auto elem : vec3) {
						diff3 += (elem - mean3) * (elem - mean3);
					}
					float stde1 = sqrt(diff1 / vec1.size());
					float stde2 = sqrt(diff2 / vec2.size());
					float stde3 = sqrt(diff3 / vec3.size());

					float thresh1 = mean1 + stde1 * ANGIO_BSCAN_THRESH_MEAN_STDEV_RATIO_INNER;
					float thresh2 = mean2 + stde2 * ANGIO_BSCAN_THRESH_MEAN_STDEV_RATIO_OUTER;
					float thresh3 = mean3 + stde3 * ANGIO_BSCAN_THRESH_MEAN_STDEV_RATIO_TOTAL;

					getImpl().layerThreshold1[line_idx] = thresh1;
					getImpl().layerThreshold2[line_idx] = thresh2;
					getImpl().layerThreshold3[line_idx] = thresh3;
					*/

					float mean, sdev, thresh;
					amplit.getMeanStddev(&mean, &sdev);
					thresh = mean + sdev * ANGIO_BSCAN_THRESH_MEAN_STDEV_RATIO;
					thresh = max(thresh, ANGIO_BSCAN_THRESH_MIN);

					getImpl().amplitMeans[line_idx] = (float)mean;
					getImpl().amplitStdevs[line_idx] = (float)sdev;
					getImpl().amplitThresholds[line_idx] = thresh;

					// LogD() << "Inner retina, line: " << line_idx << ", mean: " << mean1 << " (" << stde1 << "), regions: " << vec1.size() << ", thresh: " << thresh1;
					// LogD() << "Outer retina, line: " << line_idx << ", mean: " << mean2 << " (" << stde2 << "), regions: " << vec2.size() << ", thresh: " << thresh2;
					// LogD() << "Total retina, line: " << line_idx << ", mean: " << mean3 << " (" << stde3 << "), regions: " << vec3.size() << ", thresh: " << thresh3;
					// LogD() << "Angio b-scan, line: " << line_idx << ", mean: " << mean << " (" << sdev << "), regions: " << amplit.getWidth() * amplit.getHeight() << ", thresh: " << thresh;
				}
			}));
		}
	}

	std::for_each(workers.begin(), workers.end(), [](std::thread& t) {
		t.join();
	});
	return true;
}


auto OctAngio::AngioDecorr::calculateSignals(const AngioLayout& layout, const AngioData& data, const AngioLayers& layers, 
	int overlaps, int avgOffsetInn, int avgOffsetOut, float threshRatioInn, float threshRatioOut) -> bool
{
	CppUtil::ClockTimer::start();
	LogD() << "Calculating angio signals, lines: " << layout.numberOfLines() << ", repeats: " << layout.numberOfRepeats() << ", points: " << layout.numberOfPoints();

	auto lines = layout.numberOfLines();
	getImpl().decorrelations = vector<CvImage>(lines);
	getImpl().differentials = vector<CvImage>(lines);
	getImpl().intensities = vector<CvImage>(lines);

	if (lines <= 0) {
		return true;
	}

	// Retian region in where signals calculated. 
	LayerArrays layers1 = layers.getUpperLayers(DECORR_UPPER_LAYER_TYPE, DECORR_UPPER_LAYER_OFFSET);
	LayerArrays layers2 = layers.getLowerLayers(DECORR_LOWER_LAYER_TYPE, DECORR_LOWER_LAYER_OFFSET);

	LayerArrays ilms = layers.getUpperLayers(OcularLayerType::ILM);
	LayerArrays nfls = layers.getUpperLayers(OcularLayerType::NFL);
	LayerArrays opls = layers.getUpperLayers(OcularLayerType::OPL);
	LayerArrays ioss = layers.getUpperLayers(OcularLayerType::IOS);

	const auto width = data.getAmplitudes()[0][0].getWidth();
	const auto height = data.getAmplitudes()[0][0].getHeight();
	const auto macular = layout.isMacularScan();

	// The intensities are only read for the statistics, which are not made in user mode. 
	const auto useIntens = !GlobalSettings::isUserModeSettings();

	// The rows are calculated with AVX2 where the processor has it. The code for a single pixel below defines the 
	// signals: it does the pixels that the AVX2 code is not certain of, and all of them without AVX2. Both ways give 
	// the same values, bit for bit.
	const auto useVector = checkHardwareSupport(CV_CPU_AVX2) && checkHardwareSupport(CV_CPU_FMA3);

	concurrency::parallel_for(0, lines, [&](int line_idx)
	{
		const auto& images = data.getAmplitudes()[line_idx];
		const auto& uppers = layers1[line_idx];
		const auto& lowers = layers2[line_idx];
		const auto& ilmList = ilms[line_idx];
		const auto& nflList = nfls[line_idx];
		const auto& oplList = opls[line_idx];
		const auto& iosList = ioss[line_idx];

		auto bg_mean = getImpl().amplitMeans[line_idx];
		auto bg_stdv = getImpl().amplitStdevs[line_idx];
		auto athresh = getImpl().amplitThresholds[line_idx];
		LogD() << "Angio line: " << line_idx << ", mean: " << bg_mean << ", stdev: " << bg_stdv << ", thresh: " << athresh;

		vector<pair<int, int>> list;
		for (auto t = 1; t < images.size(); t++) {
			for (auto u = 0; u < (images.size() - t); u++) {
				list.emplace_back(u, u + t);
			}
		}

		const auto count = (int)images.size();
		vector<const float*> bits(count);
		vector<float> amps(count);
		vector<float> sqrs(count);
		for (auto i = 0; i < count; i++) {
			bits[i] = (const float*)images[i].getBitsData();
		}

		// Not initialized: every row is written once below, with 0 outside the layers.
		Mat decorrs(height, width, CV_32FC1);
		Mat differs(height, width, CV_32FC1);
		Mat intenss;
		if (useIntens) {
			intenss.create(height, width, CV_32FC1);
		}

		auto rowMin = height - 1;
		auto rowMax = 0;
		for (auto c = 0; c < width; c++) {
			rowMin = min(rowMin, uppers[c]);
			rowMax = max(rowMax, lowers[c]);
		}
		rowMin = max(rowMin, 0);
		rowMax = min(rowMax, height - 1);

		auto calculatePixel = [&](int r, int c)
		{
			const auto ilm = ilmList[c];
			const auto nfl = nflList[c];
			const auto opl = oplList[c];
			const auto ios = iosList[c];

			auto y1 = r + (r < ios ? avgOffsetInn * -1 : avgOffsetOut * -1);
			auto y2 = r + (r < ios ? avgOffsetInn * +1 : avgOffsetOut * +1);

			y1 = max(y1, 0);
			y2 = min(y2, height - 1);

			auto thresh = athresh * (r < ios ? threshRatioInn : threshRatioOut);

			// Axial average of each repeat.
			bool isOver = false;
			for (auto i = 0; i < count; i++) {
				float a = 0.0f;
				int n = 0;
				for (int y = y1; y <= y2; y++) {
					a += bits[i][y * width + c];
					n += 1;
				}
				a /= n;
				amps[i] = a;
				isOver = (isOver || a >= thresh);
			}

			// With one repeat over the threshold, every repeat is in a pair that passes it.
			if (isOver) {
				for (auto i = 0; i < count; i++) {
					sqrs[i] = squareByPow(amps[i]);
				}
			}

			bool isAvascular = false;
			auto supp = 0.0f;
			if (macular) {
				const auto AVASCULAR_HEIGHT = 7;
				if (r <= min(nfl + AVASCULAR_HEIGHT, opl)) {
					auto dmax = (float)((nfl + AVASCULAR_HEIGHT) - ilm);
					auto dist = (float)(r - ilm);
					supp = (dmax > 0 ? (1.0f - (dist / dmax)) : 0.0f);
					isAvascular = true;
				}
			}

			auto diffMax = 0.0f;
			auto decoMax = 0.0f;
			auto intsMax = 0.0f;

			for (const auto& pair : list) {
				const auto a1 = amps[pair.first];
				const auto a2 = amps[pair.second];

				auto diff = 0.0f;
				auto deco = 0.0f;
				auto ints = (a1 + a2) / 2;

				if ((a1 >= thresh || a2 >= thresh)) {
					deco = (squareByPow(a1 - a2) / (sqrs[pair.first] + sqrs[pair.second]));
					diff = fabs(a1 - a2);
				}
				if (isAvascular) {
					diff = deco * diff * supp;
				}

				diffMax = max(diffMax, diff);
				decoMax = max(decoMax, deco);
				intsMax = max(intsMax, ints);
			}

			differs.ptr<float>(r)[c] = diffMax;
			decorrs.ptr<float>(r)[c] = decoMax;
			if (useIntens) {
				intenss.ptr<float>(r)[c] = intsMax;
			}
		};

		AngioSignals::LineData signals;
		signals.width = width;
		signals.height = height;
		signals.repeats = count;
		signals.amplitudes = bits.data();
		signals.uppers = uppers.data();
		signals.lowers = lowers.data();
		signals.ilms = ilmList.data();
		signals.nfls = nflList.data();
		signals.opls = oplList.data();
		signals.ioss = iosList.data();
		signals.avgOffsetInn = avgOffsetInn;
		signals.avgOffsetOut = avgOffsetOut;
		signals.thresholdInn = athresh * threshRatioInn;
		signals.thresholdOut = athresh * threshRatioOut;
		signals.macular = macular;
		signals.decorrs = decorrs.ptr<float>(0);
		signals.differs = differs.ptr<float>(0);
		signals.intenss = (useIntens ? intenss.ptr<float>(0) : nullptr);

		vector<int> unsure(width + 1);

		for (auto r = 0; r < height; r++) {
			const auto inLayers = (r >= rowMin && r <= rowMax);

			if (inLayers && useVector && count <= AngioSignals::REPEATS_MAX) {
				const auto unsures = AngioSignals::calculateRow(signals, r, unsure.data());
				for (auto i = 0; i < unsures; i++) {
					calculatePixel(r, unsure[i]);
				}
				continue;
			}

			memset(decorrs.ptr<float>(r), 0, width * sizeof(float));
			memset(differs.ptr<float>(r), 0, width * sizeof(float));
			if (useIntens) {
				memset(intenss.ptr<float>(r), 0, width * sizeof(float));
			}
			if (inLayers) {
				for (auto c = 0; c < width; c++) {
					if (r >= uppers[c] && r <= lowers[c]) {
						calculatePixel(r, c);
					}
				}
			}
		}

		getImpl().decorrelations[line_idx].getCvMat() = decorrs;
		getImpl().differentials[line_idx].getCvMat() = differs;
		getImpl().intensities[line_idx].getCvMat() = intenss;
	});

	auto msec = CppUtil::ClockTimer::elapsedMsec();
	LogD() << "Angio signal calculated, elapsed: " << msec;
	return true;
}


auto OctAngio::AngioDecorr::updateProjectionMask(const AngioLayout & layout, const LayerArrays & uppers, const LayerArrays & lowers, bool outerFlow, int avgSize) -> bool
{
	auto lines = layout.numberOfLines();
	auto points = layout.numberOfPoints();
	auto projSize = lines * points;

	auto vertical = layout.isVerticalScan();

	getImpl().differProjection = vector<float>(projSize, 0.0f);
	getImpl().decorrProjection = vector<float>(projSize, 0.0f);

	LogD() << "Updating projection masks, lines: " << lines << ", points: " << points << ", vertical: " << vertical << ", outerFlow: " << outerFlow << ", avgSize: " << avgSize;

	concurrency::parallel_for(0, lines, [&](int line_idx)
	{
		if (line_idx >= (int)uppers.size() || line_idx >= (int)lowers.size()) {
			return;
		}

		const auto& layer1 = uppers[line_idx];
		const auto& layer2 = lowers[line_idx];
		if (layer1.size() != points || layer2.size() != points) {
			return;
		}

		const float* decorr = (const float*)getImpl().decorrelations[line_idx].getBitsData();
		const float* differ = (const float*)getImpl().differentials[line_idx].getBitsData();

		vector<float> decorrMax(points);
		vector<float> differMax(points);
		projectAxialAverages(decorr, differ, layer1.data(), layer2.data(), points, DECORR_IMAGE_HEIGHT, avgSize, 
							decorrMax.data(), differMax.data());

		for (auto c = 0; c < points; c++) {
			auto index = (vertical ? (c * lines + line_idx) : (line_idx * points + c));
			getImpl().decorrProjection[index] = decorrMax[c];
			getImpl().differProjection[index] = differMax[c];
		}
	});

	if (!GlobalSettings::isUserModeSettings()) 
	{
		auto fpos = getImpl().decorrProjection.begin();
		auto epos = getImpl().decorrProjection.end();
		auto max_val = *max_element(fpos, epos);
		auto min_val = *min_element(fpos, epos);

		float mean, stdev;
		CvImage image;
		image.fromFloat32((const unsigned char*)&getImpl().decorrProjection[0], points, lines);
		image.getMeanStddev(&mean, &stdev);
		LogD() << "Vessel mask decorr. mean: " << mean << ", stdev: " << stdev << ", min: " << min_val << ", max: " << max_val;
	}

	if (!GlobalSettings::isUserModeSettings())
	{
		auto fpos = getImpl().differProjection.begin();
		auto epos = getImpl().differProjection.end();
		auto max_val = *max_element(fpos, epos);
		auto min_val = *min_element(fpos, epos);

		float mean, stdev;
		CvImage image;
		image.fromFloat32((const unsigned char*)&getImpl().differProjection[0], points, lines);
		image.getMeanStddev(&mean, &stdev);
		LogD() << "Vessel mask differ. mean: " << mean << ", stdev: " << stdev << ", min: " << min_val << ", max: " << max_val;
	}

	getImpl().projectWidth = layout.getWidth();
	getImpl().projectHeight = layout.getHeight();
	getImpl().differAngiogram = getImpl().differProjection;
	getImpl().decorrAngiogram = getImpl().decorrProjection;
	return true;
}

auto OctAngio::AngioDecorr::updateProjectionProfiles(const AngioLayout & layout, const AngioLayers & layers,
													bool calcStats, bool applyPAR, bool modelEye,
													const std::vector<float>& maskDecorr, const std::vector<float>& maskDiffer,
													int avgOffsetInn, int avgOffsetOut, float maskWeight) -> bool
{
	auto lines = layout.numberOfLines();
	auto points = layout.numberOfPoints();
	auto projSize = lines * points;
	auto maskMean = 0.0f;

	auto vertical = layout.isVerticalScan();
	auto outerFlow = layers.isOuterRetinaFlows();

	// Retian region in where signals calculated. 
	LayerArrays slabs1 = layers.getUpperLayersOfSlab();
	LayerArrays slabs2 = layers.getLowerLayersOfSlab();

	// OPL ~ (BRM + 9)
	LayerArrays shade1 = layers.getUpperLayersOfShadowed2();
	LayerArrays shade2 = layers.getLowerLayersOfShadowed2();

	// NFL ~ (IPL + 15)
	LayerArrays vascs1 = layers.getUpperLayersOfVasculature();
	LayerArrays vascs2 = layers.getLowerLayersOfVasculature();

	LayerArrays nfls = layers.getUpperLayers(OcularLayerType::NFL);
	LayerArrays opls = layers.getUpperLayers(OcularLayerType::OPL);

	getImpl().differProjection = vector<float>(projSize, 0.0f);
	getImpl().decorrProjection = vector<float>(projSize, 0.0f);
	getImpl().decorrProjectionMax = vector<float>(projSize, 0.0f);
	getImpl().intensProjection = vector<float>(projSize, 0.0f);
	getImpl().offsetProjection = vector<float>(projSize, 0.0f);

	if (calcStats) {
		getImpl().bscanDecorrLists = vector<vector<float>>(lines);
		getImpl().bscanDecorrMeans = vector<float>(lines, 0.0f);
		getImpl().bscanDecorrStdevs = vector<float>(lines, 0.0f);
		getImpl().bscanDecorrMaxVals = vector<float>(lines, 0.0f);

		getImpl().bscanIntensLists = vector<vector<float>>(lines);
		getImpl().bscanIntensMeans = vector<float>(lines, 0.0f);
		getImpl().bscanIntensStdevs = vector<float>(lines, 0.0f);
		getImpl().bscanIntensMaxVals = vector<float>(lines, 0.0f);
	}

	bool projMask = applyPAR;
	if (projMask) {
		if (layout.scanRangeX() <= DECORR_PROJECT_REMOVE_RANGE_MAX &&
			maskDecorr.size() == projSize && maskDiffer.size() == projSize) {
			maskMean = std::accumulate(maskDecorr.begin(), maskDecorr.end(), 0.0f) / projSize;
			maskMean = maskMean * maskWeight;
		}
		else {
			projMask = false;
		}
	}

	bool isFovea = false;
	int fovea_cx = 0, fovea_cy = 0;
	if (!modelEye) {
		if (layout.isFoveaCenter()) {
			if (layout.getFoveaCenterInPixel(fovea_cx, fovea_cy)) {
				isFovea = true;
			}
		}
	}

	auto avgSize = (outerFlow ? avgOffsetOut : avgOffsetInn);
	LogD() << "Updating projection profiles, lines: " << lines << ", points: " << points << ", vertical: " << vertical << ", outFlow: " << outerFlow << ", projMask: " << projMask << ", avgSize: " << avgSize;

	const auto height = DECORR_IMAGE_HEIGHT;
	const auto pixelSizeX = layout.getPixelSizeX();
	const auto pixelSizeY = layout.getPixelSizeY();

	concurrency::parallel_for(0, lines, [&](int line_idx)
	{
		const float* decorr = (const float*)getImpl().decorrelations[line_idx].getBitsData();
		const float* differ = (const float*)getImpl().differentials[line_idx].getBitsData();

		const auto& uppers = slabs1[line_idx];
		const auto& lowers = slabs2[line_idx];

		bool useTailMask = false;
		if (vascs1.size() > line_idx && vascs1[line_idx].size() == points &&
			vascs2.size() > line_idx && vascs2[line_idx].size() == points) {
			useTailMask = true;
		}

		bool fromBase = false;
		if (shade1.size() > line_idx && shade1[line_idx].size() == points &&
			shade2.size() > line_idx && shade2[line_idx].size() == points) {
			fromBase = true;
		}

		SlabColumns slab;
		slab.uppers.resize(points);
		slab.lowers.resize(points);
		slab.shadeRows.assign(points, height);
		slab.shadeRatios.assign(points, 1.0f);
		slab.foveaRows.assign(points, -1);
		slab.foveaRatios.assign(points, 1.0f);

		// Where the values of each column start in the lists for the statistics.
		vector<int> listStarts(points);
		auto listSize = 0;

		// The vector version of log10 could round differently, and so change the angiogram.
#pragma loop(no_vector)
		for (auto c = 0; c < points; c++) {
			slab.uppers[c] = min(max(uppers[c], 0), height - 1);
			slab.lowers[c] = min(max(lowers[c], 0), height - 1);

			listStarts[c] = listSize;
			listSize += max(slab.lowers[c] - slab.uppers[c] + 1, 0);

			// Projection artifact removal.
			if (useTailMask && projMask && fromBase) {
				auto index = (vertical ? (c * lines + line_idx) : (line_idx * points + c));
				auto coeff = max(maskDecorr[index], maskMean);
				if (coeff > 0.001f) { // ANGIO_PROJ_MASK_VALUE_MIN) {
					auto ratio = (1.0f - log10(10.0f * coeff + 0.001f)); // *maskWeight); // *0.25f;
					slab.shadeRows[c] = shade1[line_idx][c];
					slab.shadeRatios[c] = min(max(ratio, 0.0f), 1.0f);
				}
			}

			// Foveal avascular zone.
			if (isFovea) {
				const auto AVASCULAR_HEIGHT = 7;
				const auto FOVEA_CENTER_RADIUS = 0.45f;

				// The fovea position is in image pixels: a vertical scan has a column per line.
				auto x_dist = abs((vertical ? line_idx : c) - fovea_cx) * pixelSizeX;
				auto y_dist = abs((vertical ? c : line_idx) - fovea_cy) * pixelSizeY;
				auto dist = sqrt((x_dist * x_dist) + (y_dist * y_dist));
				if (dist < FOVEA_CENTER_RADIUS) {
					slab.foveaRows[c] = min(nfls[line_idx][c] + AVASCULAR_HEIGHT, opls[line_idx][c]);
					slab.foveaRatios[c] = dist * dist * 5.0f;
				}
			}
		}

		float* decorrList = nullptr;
		if (calcStats) {
			getImpl().bscanDecorrLists[line_idx].resize(listSize);
			decorrList = getImpl().bscanDecorrLists[line_idx].data();
		}

		vector<float> decorrMax(points);
		vector<float> differMax(points);
		vector<int> maxRows(points);
		projectSlabAverages(decorr, differ, slab, points, height, avgSize, 
							decorrMax.data(), differMax.data(), maxRows.data(), decorrList, listStarts.data());

		for (auto c = 0; c < points; c++) {
			auto index = (vertical ? (c * lines + line_idx) : (line_idx * points + c));
			getImpl().decorrProjection[index] = decorrMax[c];
			getImpl().differProjection[index] = differMax[c];
			getImpl().decorrProjectionMax[index] = decorrMax[c];

			if (maxRows[c] >= 0) {
				auto base = (fromBase ? shade2[line_idx][c] : lowers[c]);
				getImpl().offsetProjection[index] = max((float)(base - maxRows[c]), 0.0f);
			}
		}

		if (calcStats) {
			// Without the intensities (signals calculated in user mode, or read from a file) their statistics are 0.
			auto& intensList = getImpl().bscanIntensLists[line_idx];
			intensList.assign(listSize, 0.0f);

			if (getImpl().intensities.size() > line_idx) {
				const float* intens = (const float*)getImpl().intensities[line_idx].getBitsData();
				vector<float> intensMax(points, 0.0f);

				for (auto r = 0; intens != nullptr && r < height; r++) {
					for (auto c = 0; c < points; c++) {
						if (r >= slab.uppers[c] && r <= slab.lowers[c]) {
							auto it = intens[r * points + c];
							intensList[listStarts[c] + r - slab.uppers[c]] = it;
							intensMax[c] = (intensMax[c] < it ? it : intensMax[c]);
						}
					}
				}
				for (auto c = 0; c < points; c++) {
					auto index = (vertical ? (c * lines + line_idx) : (line_idx * points + c));
					getImpl().intensProjection[index] = intensMax[c];
				}
			}
		}
	});

	{
		auto fpos = getImpl().decorrProjection.begin();
		auto epos = getImpl().decorrProjection.end();
		auto max_val = *max_element(fpos, epos);
		auto min_val = *min_element(fpos, epos);

		float mean, stdev;
		CvImage image;
		image.fromFloat32((const unsigned char*)&getImpl().decorrProjection[0], points, lines);
		image.getMeanStddev(&mean, &stdev);
		LogD() << "Projection decorr. mean: " << mean << ", stdev: " << stdev << ", min: " << min_val << ", max: " << max_val;
	}

	{
		auto fpos = getImpl().differProjection.begin();
		auto epos = getImpl().differProjection.end();
		auto max_val = *max_element(fpos, epos);
		auto min_val = *min_element(fpos, epos);

		float mean, stdev;
		CvImage image;
		image.fromFloat32((const unsigned char*)&getImpl().differProjection[0], points, lines);
		image.getMeanStddev(&mean, &stdev);
		LogD() << "Projection differ. mean: " << mean << ", stdev: " << stdev << ", min: " << min_val << ", max: " << max_val;
	}

	getImpl().projectWidth = layout.getWidth();
	getImpl().projectHeight = layout.getHeight();
	getImpl().differAngiogram = getImpl().differProjection;
	getImpl().decorrAngiogram = getImpl().decorrProjection;
	return true;
}


bool OctAngio::AngioDecorr::checkIfDecorrelationsLoaded(int lines, int points, int repeats)
{
	if (getImpl().decorrelations.size() != lines || getImpl().differentials.size() != lines) {
		return false; 
	}

	if (getImpl().decorrelations.empty() || getImpl().differentials.empty()) {
		return false;
	}

	if (getImpl().decorrelations[0].getWidth() != points ||
		getImpl().differentials[0].getWidth() != points) {
		return false;
	}
	return true;
}


bool OctAngio::AngioDecorr::calculateBscanImageStats(const AngioLayout & layout)
{
	int lines = layout.numberOfLines();
	if (getImpl().bscanDecorrLists.size() != lines ||
		getImpl().bscanIntensLists.size() != lines) {
		return false;
	}


	for (int i = 0; i < lines; i++) {
		const auto& decors = getImpl().bscanDecorrLists[i];
		const auto& intens = getImpl().bscanIntensLists[i];

		if (decors.size() > 100) {
			auto sorted = decors;
			sort(sorted.begin(), sorted.end(), greater<float>());
			auto quater = (int)(sorted.size() * 0.05f);
			auto value = sorted[quater];

			auto dvect = vector<float>(quater);
			auto ivect = vector<float>(quater);
			int count = 0;

			for (int i = 0; i < decors.size(); i++) {
				if (decors[i] >= value) {
					dvect[count] = decors[i];
					ivect[count] = intens[i];
					if (++count >= quater) {
						break;
					}
				}
			}

			if (dvect.size() > 0)
			{
				auto first = dvect.begin();
				auto last = dvect.end();
				auto sum = accumulate(first, last, 0.0f);
				auto mean = sum / quater;
				auto vmax = *max_element(dvect.begin(), dvect.end());

				vector<float> diff(quater);
				std::transform(first, last, diff.begin(), [mean](float x) { return x - mean; });
				auto sq_sum = inner_product(diff.begin(), diff.end(), diff.begin(), 0.0f);
				auto stdev = (float)sqrt(sq_sum / (quater - 1.0f));

				getImpl().bscanDecorrMeans[i] = mean;
				getImpl().bscanDecorrStdevs[i] = stdev;
				getImpl().bscanDecorrMaxVals[i] = vmax;
			}
			else {
				getImpl().bscanDecorrMeans[i] = 0.0f;
				getImpl().bscanDecorrStdevs[i] = 0.0f;
				getImpl().bscanDecorrMaxVals[i] = 0.0f;
			}

			if (ivect.size() > 0)
			{
				auto first = ivect.begin();
				auto last = ivect.end();
				auto sum = accumulate(first, last, 0.0f);
				auto mean = sum / quater;
				auto vmax = *max_element(ivect.begin(), ivect.end());

				vector<float> diff(quater);
				std::transform(first, last, diff.begin(), [mean](float x) { return x - mean; });
				auto sq_sum = inner_product(diff.begin(), diff.end(), diff.begin(), 0.0f);
				auto stdev = (float)sqrt(sq_sum / (quater - 1.0f));

				getImpl().bscanIntensMeans[i] = mean;
				getImpl().bscanIntensStdevs[i] = stdev;
				getImpl().bscanIntensMaxVals[i] = vmax;
			}
			else {
				getImpl().bscanIntensMeans[i] = 0.0f;
				getImpl().bscanIntensStdevs[i] = 0.0f;
				getImpl().bscanIntensMaxVals[i] = 0.0f;
			}
		}
		else {
			getImpl().bscanDecorrMeans[i] = 0.0f;
			getImpl().bscanDecorrStdevs[i] = 0.0f;
			getImpl().bscanDecorrMaxVals[i] = 0.0f;
			getImpl().bscanIntensMeans[i] = 0.0f;
			getImpl().bscanIntensStdevs[i] = 0.0f;
			getImpl().bscanIntensMaxVals[i] = 0.0f;
		}
	}
	return true;
}


bool OctAngio::AngioDecorr::calculateProjectionStats(bool modelEye)
{
	auto intens = getImpl().intensProjection;
	auto decors = getImpl().decorrProjectionMax;
	auto differs = getImpl().differProjection;

	for (int t = 0; t <= 3; t++)
	{
		auto percent = (t * 30 + 10) / 100.0f;
		auto sorted = decors;
		sort(sorted.begin(), sorted.end(), greater<float>());
		auto quater = (int)(sorted.size() * percent) - 1;
		auto value = sorted[quater];

		auto dvect = vector<float>(quater);
		auto ivect = vector<float>(quater);
		auto fvect = vector<float>(quater);
		int count = 0;

		for (int i = 0; i < decors.size(); i++) {
			if (decors[i] >= value) {
				dvect[count] = decors[i];
				ivect[count] = intens[i];
				fvect[count] = differs[i];
				if (++count >= quater) {
					break;
				}
			}
		}

		{
			auto first = dvect.begin();
			auto last = dvect.end();
			auto sum = accumulate(first, last, 0.0f);
			auto mean = sum / quater;
			auto vmax = *max_element(dvect.begin(), dvect.end());

			vector<float> diff(quater);
			std::transform(first, last, diff.begin(), [mean](float x) { return x - mean; });
			auto sq_sum = inner_product(diff.begin(), diff.end(), diff.begin(), 0.0f);
			auto stdev = (float)sqrt(sq_sum / (quater - 1.0f));

			getImpl().decorrMean = mean;
			getImpl().decorrStdev = stdev;
			getImpl().decorrMaxVal = vmax;
			LogD() << "Projection decorrs, p-" << percent << ", avg: " << mean << ", stdev: " << stdev << ", max: " << vmax;
		}

		{
			auto first = fvect.begin();
			auto last = fvect.end();
			auto sum = accumulate(first, last, 0.0f);
			auto mean = sum / quater;
			auto vmax = *max_element(fvect.begin(), fvect.end());

			vector<float> diff(quater);
			std::transform(first, last, diff.begin(), [mean](float x) { return x - mean; });
			auto sq_sum = inner_product(diff.begin(), diff.end(), diff.begin(), 0.0f);
			auto stdev = (float)sqrt(sq_sum / (quater - 1.0f));

			getImpl().differMean = mean;
			getImpl().differStdev = stdev;
			getImpl().differMaxVal = vmax;

			LogD() << "Projection differs, p-" << percent << ", avg: " << mean << ", stdev: " << stdev << ", max: " << vmax;
		}

		{
			auto first = ivect.begin();
			auto last = ivect.end();
			auto sum = accumulate(first, last, 0.0f);
			auto mean = sum / quater;
			auto vmax = *max_element(ivect.begin(), ivect.end());

			vector<float> diff(quater);
			std::transform(first, last, diff.begin(), [mean](float x) { return x - mean; });
			auto sq_sum = inner_product(diff.begin(), diff.end(), diff.begin(), 0.0f);
			auto stdev = (float)sqrt(sq_sum / (quater - 1.0f));

			getImpl().intensMean = mean;
			getImpl().intensStdev = stdev;
			getImpl().intensMaxVal = vmax;

			LogD() << "Projection intenss, p-" << percent << ", avg: " << mean << ", stdev: " << stdev << ", max: " << vmax;
		}
	}

	if (modelEye) 
	{
		auto percent = 0.25f;
		auto sorted = decors;
		sort(sorted.begin(), sorted.end(), greater<float>());
		auto quater = (int)(sorted.size() * percent) - 1;
		auto value = sorted[quater];

		auto dvect = vector<float>(quater);
		auto ivect = vector<float>(quater);
		auto fvect = vector<float>(quater);
		int count = 0;

		for (int i = 0; i < decors.size(); i++) {
			if (decors[i] < value) {
				dvect[count] = decors[i];
				ivect[count] = intens[i];
				fvect[count] = differs[i];
				if (++count >= quater) {
					break;
				}
			}
		}

		{
			auto first = dvect.begin();
			auto last = dvect.end();
			auto sum = accumulate(first, last, 0.0f);
			auto mean = sum / quater;
			auto vmax = *max_element(dvect.begin(), dvect.end());

			vector<float> diff(quater);
			std::transform(first, last, diff.begin(), [mean](float x) { return x - mean; });
			auto sq_sum = inner_product(diff.begin(), diff.end(), diff.begin(), 0.0f);
			auto stdev = (float)sqrt(sq_sum / (quater - 1.0f));

			getImpl().decorrMean = mean;
			getImpl().decorrStdev = stdev;
			getImpl().decorrMaxVal = vmax;
			LogD() << "Background decorrs, p-" << percent << ", avg: " << mean << ", stdev: " << stdev << ", max: " << vmax;
		}
	}

	return true;
}


bool OctAngio::AngioDecorr::normalizeProjectionProfiles(const AngioLayout& layout, const AngioLayers& layers, float decorrMin, float decorrMax, float differMin, float differMax, float dropoff)
{
	normalizeDifferAngiogram(layout, layers, differMin, differMax, dropoff, false);
	normalizeDecorrAngiogram(layout, layers, decorrMin, decorrMax, dropoff, false);
	return true;
}


bool OctAngio::AngioDecorr::normalizeDifferAngiogram(const AngioLayout & layout, const AngioLayers & layers, float rangeMin, float rangeMax, float sizeMin, bool modelEye)
{
	int w = layout.getWidth();
	int h = layout.getHeight();

	auto& projs = getImpl().differAngiogram;
	if (projs.size() <= 0) {
		return false;
	}

	auto fpos = projs.begin();
	auto epos = projs.end();
	auto max_val = *max_element(fpos, epos);
	auto min_val = *min_element(fpos, epos);

	float mean, stdev;
	CvImage image;
	image.fromFloat32((const unsigned char*)&projs[0], w, h);
	image.getMeanStddev(&mean, &stdev);

	float rangeDiff = (mean + stdev) * 0.5f;
	rangeDiff = max(rangeDiff, sizeMin);
	
	auto data = projs;
	std::sort(data.begin(), data.end());

	auto min_idx = (int)((rangeMin / 100.0) * (data.size() - 1));
	auto max_idx = (int)((rangeMax / 100.0) * (data.size() - 1));
	min_idx = min(max(min_idx, 0), (int)data.size() - 1);
	max_idx = min(max(max_idx, 0), (int)data.size() - 1);

	auto min_norm = data[min_idx];
	auto max_norm = data[max_idx];

	if (modelEye) {
		min_norm = min(min_val, 0.0f);
		max_norm = max(max_val, 2500.0f);
	}
	else {
		if ((max_norm - min_norm) < rangeDiff) {
			max_norm = min_norm + rangeDiff;
		}
	}

	std::for_each(projs.begin(), projs.end(), [&](float &elem) { elem = max(elem, min_norm); });
	std::for_each(projs.begin(), projs.end(), [&](float &elem) { elem = min(elem, max_norm); });

	LogD() << "Angio normalization (Differ.), min: " << min_val << ", max: " << max_val << ", mean: " << mean << ", stdev: " << stdev << ", meye: " << modelEye;
	LogD() << "Differ. Normalization range: " << rangeMin << " ~ " << rangeMax << ", value: " << min_norm << " ~ " << max_norm;

	if (max_norm > 0.0f) {
		if (max_norm > min_norm) {
			std::transform(fpos, epos, fpos, bind2nd(minus<float>(), min_norm));
			std::transform(fpos, epos, fpos, bind2nd(divides<float>(), (max_norm - min_norm)));
		}
	}
	return true;
}

bool OctAngio::AngioDecorr::normalizeDecorrAngiogram(const AngioLayout& layout, const AngioLayers& layers, float rangeMin, float rangeMax, float sizeMin, bool modelEye)
{
	int w = layout.getWidth();
	int h = layout.getHeight();

	auto& projs = getImpl().decorrAngiogram;
	if (projs.size() <= 0) {
		return false;
	}

	CvImage image;
	float mean, stdev;

	if (layers.isOuterRetinaFlows())
	{
		image.fromFloat32((const unsigned char*)&projs[0], w, h);
		image.applyGuidedFilter();
		image.getMeanStddev(&mean, &stdev);
		auto vect = image.copyDataInFloats();

		auto min_proj = *std::min_element(projs.begin(), projs.end());
		auto max_proj = *std::max_element(projs.begin(), projs.end());
		auto min_blur = *std::min_element(vect.begin(), vect.end());
		auto max_blur = *std::max_element(vect.begin(), vect.end());
		LogD() << "Decorr. projection, min: " << min_proj << ", max: " << max_proj << ", blurred min: " << min_blur << ", max: " << max_blur;

		auto vals = vect;
		std::sort(vals.begin(), vals.end());

		auto range_w_min = 0.0f;// rangeMin;
		auto range_w_max = 100.0f;// rangeMax;
		auto w_idx1 = (int)((range_w_min / 100.0) * (vals.size() - 1));
		auto w_idx2 = (int)((range_w_max / 100.0) * (vals.size() - 1));
		w_idx1 = min(max(w_idx1, 0), (int)vals.size() - 1);
		w_idx2 = min(max(w_idx2, 0), (int)vals.size() - 1);
		auto min_wdat = vals[w_idx1];
		auto max_wdat = vals[w_idx2];
		auto wdat_size = (max_wdat - min_wdat + 0.00001f);

		auto y1 = (h * 0.0f);
		auto y2 = (h * 1.0f);
		auto x1 = (w * 0.15f);
		auto x2 = (w * 0.85f);
		auto wsum = 0.0f;
		auto xsum = 0.0f;
		auto ysum = 0.0f;

		for (int y = y1; y < y2; y++) {
			for (int x = x1; x < x2; x++) {
				auto idx = y * w + x;
				auto val = vect[idx];
				val = (val - min_wdat) / wdat_size;
				val = max(val, 0.0f);
				val = pow(val, 2.0);
				wsum += val;
				xsum += (x * val);
				ysum += (y * val);
			}
		}
		auto xcen = 0.0f;
		auto ycen = 0.0f;
		xcen = xsum / wsum;
		ycen = ysum / wsum;

		LogD() << "Decorr. masks norm. range: " << range_w_min << " ~ " << range_w_max << ", min: " << min_wdat << ", max: " << max_wdat << ", xcen: " << xcen << ", ycen: " << ycen;

		auto alpha = 0.5f;
		auto pi = (float)NumericFunc::PI();
		auto tsize = 256.0f;
		auto wghts = vector<float>(w * h);
		auto supps = vector<float>(w * h);

		for (int y = 0; y < h; y++) {
			for (int x = 0; x < w; x++) {
				auto idx = y * w + x;
				auto r = sqrt(pow((x - xcen), 2.0f) + pow((y - ycen), 2.0f));
				auto t = min(r / tsize, 1.0f);
				auto A = 1.0f - alpha * (1.0f - std::cos(pi * t)) * 0.5f;
				auto W = (vect[idx] * A * 10.0f);
				wghts[idx] = W;
			}
		}

		std::transform(projs.begin(), projs.end(), wghts.begin(), supps.begin(), [](float e1, float e2) { return e1 * e2; });
		{
			auto min_wght = *std::min_element(wghts.begin(), wghts.end());
			auto max_wght = *std::max_element(wghts.begin(), wghts.end());
			auto min_supp = *std::min_element(supps.begin(), supps.end());
			auto max_supp = *std::max_element(supps.begin(), supps.end());
			LogD() << " Decorr. weight, min: " << min_wght << ", max: " << max_wght << ", suppressed min: " << min_supp << ", max: " << max_supp;
		}

		wsum = xsum = ysum = 0.0f;
		for (int y = 0; y < h; y++) {
			for (int x = 0; x < w; x++) {
				auto idx = y * w + x;
				auto val = supps[idx];
				val = max(val, 0.0f);
				val = pow(val, 2.0);
				wsum += val;
				xsum += (x * val);
				ysum += (y * val);
			}
		}
		xcen = xsum / wsum;
		ycen = ysum / wsum;

		auto min_supp = *std::min_element(supps.begin(), supps.end());
		auto max_supp = *std::max_element(supps.begin(), supps.end());
		alpha = max_supp / (1.0f + fabs(max_supp));
		alpha = min(max(alpha, 0.1f), 0.5f);

		LogD() << "Decorr. recenter, xcen: " << xcen << ", ycen: " << ycen << ", alpha: " << alpha;

		for (int y = 0; y < h; y++) {
			for (int x = 0; x < w; x++) {
				auto idx = y * w + x;
				auto r = sqrt(pow((x - xcen), 2.0f) + pow((y - ycen), 2.0f));
				auto t = min(r / tsize, 1.0f);
				auto A = 1.0f - alpha * (1.0f - std::cos(pi * t)) * 0.5f;
				auto W = (vect[idx] * A * 10.0f);
				wghts[idx] = W;
			}
		}
		std::transform(projs.begin(), projs.end(), wghts.begin(), supps.begin(), [](float e1, float e2) { return e1 * e2; });
		std::copy(supps.begin(), supps.end(), projs.begin());
		{
			auto min_wght = *std::min_element(wghts.begin(), wghts.end());
			auto max_wght = *std::max_element(wghts.begin(), wghts.end());
			auto min_supp = *std::min_element(supps.begin(), supps.end());
			auto max_supp = *std::max_element(supps.begin(), supps.end());
			LogD() << " Decorr. weight, min: " << min_wght << ", max: " << max_wght << ", suppressed min: " << min_supp << ", max: " << max_supp;
		}
		/*
		std::sort(supps.begin(), supps.end());
		auto s_idx1 = (int)((99.9 / 100.0) * (vals.size() - 1));
		auto s_idx2 = (int)((99.5 / 100.0) * (vals.size() - 1));
		auto s_idx3 = (int)((99 / 100.0) * (vals.size() - 1));
		auto s_idx4 = (int)((97.5 / 100.0) * (vals.size() - 1));
		auto s_idx5 = (int)((95 / 100.0) * (vals.size() - 1));
		LogD() << "Suppressed, " << supps[s_idx1] << ", " << supps[s_idx2] << ", " << supps[s_idx3] << ", " << supps[s_idx4] << ", " << supps[s_idx5];
		*/
	}

	auto fpos = projs.begin();
	auto epos = projs.end();
	auto max_val = *max_element(fpos, epos);
	auto min_val = *min_element(fpos, epos);

	image.fromFloat32((const unsigned char*)&projs[0], w, h);
	image.getMeanStddev(&mean, &stdev);
	float rangeDiff = (mean + stdev) * 0.5f;
	rangeDiff = max(rangeDiff, sizeMin);

	auto data = projs;
	std::sort(data.begin(), data.end());

	auto min_idx = (int)((rangeMin / 100.0) * (data.size() - 1));
	auto max_idx = (int)((rangeMax / 100.0) * (data.size() - 1));
	min_idx = min(max(min_idx, 0), (int)data.size() - 1);
	max_idx = min(max(max_idx, 0), (int)data.size() - 1);

	auto min_norm = data[min_idx];
	auto max_norm = data[max_idx];

	if (modelEye) {
		min_norm = min(min_val, 0.0f);
		max_norm = max(max_val, 1.0f);
	}
	else {
		/*
		if (layers.isOuterRetinaFlows()) {
			if (max_val < 1.0f) {
				max_norm = max_norm * (1.0f / max_val);
				max_norm = min(max_norm, 1.0f);
			}
		}
		*/
		if ((max_norm - min_norm) < rangeDiff) {
			max_norm = min_norm + rangeDiff;
		}
	}

	std::for_each(projs.begin(), projs.end(), [&](float &elem) { elem = max(elem, min_norm); });
	std::for_each(projs.begin(), projs.end(), [&](float &elem) { elem = min(elem, max_norm); });

	LogD() << "Angio normalization (Decorr.), min: " << min_val << ", max: " << max_val << ", mean: " << mean << ", stdev: " << stdev << ", meye: " << modelEye;
	LogD() << "Decorr. Normalization range: " << rangeMin << " ~ " << rangeMax << ", value: " << min_norm << " ~ " << max_norm;

	if (max_norm > 0.0f) {
		if (max_norm > min_norm) {
			std::transform(fpos, epos, fpos, bind2nd(minus<float>(), min_norm));
			std::transform(fpos, epos, fpos, bind2nd(divides<float>(), (max_norm - min_norm)));
		}
	}
	return true;
}


bool OctAngio::AngioDecorr::denoiseProjectionProfiles(int lines, int points, float decorrMin, float decorrMax)
{
	{
		auto& projs = getImpl().decorrAngiogram;
		if (projs.size() <= 0) {
			return false;
		}

		auto fpos = projs.begin();
		auto epos = projs.end();
		auto max_v = *max_element(fpos, epos);
		auto min_v = *min_element(fpos, epos);

		float mean, stdev;
		CvImage image;
		image.fromFloat32((const unsigned char*)&projs[0], points, lines);
		image.getMeanStddev(&mean, &stdev);

		float valueMax = min(mean + stdev * 3.5f, max_v);
		float valueMin = mean * 0.5f;
		valueMax = min(max(valueMax, valueMin + 0.35f), 1.0f);

		if (decorrMin > 0.0f) {
			valueMin = decorrMin;
		}
		if (decorrMax > 0.0f) {
			valueMax = decorrMax;
		}

		LogD() << "Angio normalization (Decorr.), min: " << min_v << ", max: " << max_v << ", mean: " << mean << ", stdev: " << stdev;
		LogD() << "Decorr. Normalization range: " << valueMin << ", " << valueMax;

		std::for_each(fpos, epos, [&](float &elem) { elem = (elem < valueMin ? 0.0f : elem); });
		std::for_each(fpos, epos, [&](float &elem) { elem = (elem > valueMax ? 0.0f : elem); });
	}
	return true;
}

std::vector<CvImage>& OctAngio::AngioDecorr::decorrelations(void) const
{
	return getImpl().decorrelations;
}

std::vector<CvImage>& OctAngio::AngioDecorr::differentials(void) const
{
	return getImpl().differentials;
}


vector<float>& OctAngio::AngioDecorr::decorrAngiogram(void) const
{
	return getImpl().decorrAngiogram;
}

vector<float>& OctAngio::AngioDecorr::differAngiogram(void) const
{
	return getImpl().differAngiogram;
}

vector<float>& OctAngio::AngioDecorr::outputAngiogram(void) const
{
	return getImpl().outputAngiogram;
}

std::vector<float>& OctAngio::AngioDecorr::decorrProjectionMax(void) const
{
	return getImpl().decorrProjectionMax;
}

std::vector<float>& OctAngio::AngioDecorr::decorrProjectionMask(void) const
{
	return getImpl().decorrProjectionMask;
}

std::vector<float>& OctAngio::AngioDecorr::differProjectionMask(void) const
{
	return getImpl().differProjectionMask;
}

std::vector<float>& OctAngio::AngioDecorr::decorrAxialOffsets(void) const
{
	return getImpl().offsetProjection;
}


CppUtil::CvImage OctAngio::AngioDecorr::decorrAngiogramImage(bool axialMax) const
{
	int w = getImpl().projectWidth;
	int h = getImpl().projectHeight;

	auto& decors = (axialMax ? decorrProjectionMax() : decorrAngiogram());
	if (decors.empty() || decors.size() != w * h) {
		return CppUtil::CvImage();
	}

	CvImage image;
	image.fromFloat32((const unsigned char*)&decors[0], w, h);
	return image;
}


CppUtil::CvImage OctAngio::AngioDecorr::differAngiogramImage(void) const
{
	int w = getImpl().projectWidth;
	int h = getImpl().projectHeight;

	auto& differs = differAngiogram();
	if (differs.empty() || differs.size() != w * h) {
		return CppUtil::CvImage();
	}

	CvImage image;
	image.fromFloat32((const unsigned char*)&differs[0], w, h);
	return image;
}


float * OctAngio::AngioDecorr::getDecorrelationData(int index)
{
	if (getImpl().decorrelations.size() < index) {
		return nullptr;
	}

	auto& image = getImpl().decorrelations[index];
	if (image.getWidth() < 0 || image.getHeight() < 0) {
		return nullptr;
	}

	return (float*)image.getBitsData();
}


float * OctAngio::AngioDecorr::getDifferentialsData(int index)
{
	if (getImpl().differentials.size() < index) {
		return nullptr;
	}

	auto& image = getImpl().differentials[index];
	if (image.getWidth() < 0 || image.getHeight() < 0) {
		return nullptr;
	}

	return (float*)image.getBitsData();
}


CppUtil::CvImage OctAngio::AngioDecorr::getDecorrelationImage(int index)
{
	if (getImpl().decorrelations.size() < index) {
		return CppUtil::CvImage();
	}

	auto& image = getImpl().decorrelations[index];
	if (image.getWidth() < 0 || image.getHeight() < 0) {
		return CppUtil::CvImage();
	}

	return image;
}


CppUtil::CvImage OctAngio::AngioDecorr::getDifferentialsImage(int index)
{
	if (getImpl().differentials.size() < index) {
		return CppUtil::CvImage();
	}

	auto& image = getImpl().differentials[index];
	if (image.getWidth() < 0 || image.getHeight() < 0) {
		return CppUtil::CvImage();
	}

	return image;
}


float & OctAngio::AngioDecorr::backgroundThreshold(void)
{
	return getImpl().backgroundThreshold;
}


void OctAngio::AngioDecorr::getDecorrelationStat(float & mean, float & stdev, float & maxval)
{
	mean = getImpl().decorrMean;
	stdev = getImpl().decorrStdev;
	maxval = getImpl().decorrMaxVal;
	return;
}


void OctAngio::AngioDecorr::getIntensityStat(float & mean, float & stdev, float & maxval)
{
	mean = getImpl().intensMean;
	stdev = getImpl().intensStdev;
	maxval = getImpl().intensMaxVal;
	return;
}


void OctAngio::AngioDecorr::getDecorrelationStatOfBscan(int index, float & mean, float & stdev, float & maxval)
{
	if (index >= 0 && index < getImpl().bscanDecorrMeans.size()) {
		mean = getImpl().bscanDecorrMeans[index];
		stdev = getImpl().bscanDecorrStdevs[index];
		maxval = getImpl().bscanDecorrMaxVals[index];
	}
	else {
		mean = stdev = maxval = 0.0f;
	}
	return;
}


void OctAngio::AngioDecorr::getIntensityStatOfBscan(int index, float & mean, float & stdev, float & maxval)
{
	if (index >= 0 && index < getImpl().bscanIntensMeans.size()) {
		mean = getImpl().bscanIntensMeans[index];
		stdev = getImpl().bscanIntensStdevs[index];
		maxval = getImpl().bscanIntensMaxVals[index];
	}
	else {
		mean = stdev = maxval = 0.0f;
	}
	return;
}


AngioDecorr::AngioDecorrImpl & OctAngio::AngioDecorr::getImpl(void) const
{
	return *d_ptr;
}
