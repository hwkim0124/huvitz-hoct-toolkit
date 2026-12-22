#pragma once

#include "CppUtilDef.h"

#include <string>
#include <memory>
#include <utility>
#include <vector>


namespace cv {
	class Mat;
}


namespace CppUtil
{
	class CvImage;

	class CPPUTIL_DLL_API CvProcess
	{
	public:
		CvProcess();
		virtual ~CvProcess();

		CvProcess(CvProcess&& rhs);
		CvProcess& operator=(CvProcess&& rhs);
		CvProcess(const CvProcess& rhs);
		CvProcess& operator=(const CvProcess& rhs);

	public:
		bool startAveraging(CvImage& image);
		// bool insertAveraging(CvImage& image, double ccLimit = 0.90, int numIters = 1000, double termEps = 1e-3);
		bool insertAveraging(CvImage& image, double ccLimit = 0.90, int numIters = 100, double termEps = 1e-2);
		int closeAveraging(CvImage& image);

		bool registerAngioImages(int lineIdx, int imageIdx, CvImage& imgRefer, CvImage& imgRegist, int numIters = 500, double termEps = 1e-4, double ccLimit = 0.85);
		// Aligns every further image of one line to its first image, as registerAngioImages() does one by one.
		bool registerAngioRepeats(int lineIdx, std::vector<CvImage>& images, int numIters = 500, double termEps = 1e-4, double ccLimit = 0.85);
		bool computeTranslation(CvImage& imgRefer, CvImage& imgImage, float& transX, float& transY, float& ecc, int numIters = 500, double termEps = 1e-4, double ccLimit = 0.85);
		// computeTranslation() for each pair (reference, image), in order: entry k of transX, transY and ecc is
		// pairs[k], and stays 0 where computeTranslation() would fail. Returns the number of pairs that did not fail.
		// Where a pair's reference is the image of the pair before, the smoothed copy made of it for that pair is
		// used again, so a run of neighbouring images is faster than the pairs one by one.
		int computeTranslations(const std::vector<std::pair<CvImage*, CvImage*>>& pairs, std::vector<float>& transX, std::vector<float>& transY, std::vector<float>& ecc, int numIters = 500, double termEps = 1e-4);

	private:
		struct CvProcessImpl;
		std::unique_ptr<CvProcessImpl> d_ptr;
		CvProcess::CvProcessImpl& getImpl(void);
	};
}

