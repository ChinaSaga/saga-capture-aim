// Test the evaluation matching itself as well as runtime confidence boundaries.
#define wmain calibration_tool_entry
#include "calibrate_confidence.cpp"
#undef wmain
#include "../src/ConfidenceCalibration.h"
#include <cassert>
#include <limits>

int main() {
    using namespace confidence_calibration;
    float previous=0;
    for(const auto& v:table) {
        assert(v.ratio>0.f && v.ratio<=1.f && v.ratio>=previous);
        assert(std::abs(effective(.5f,v.size)-.5f*v.ratio)<1e-6f);
        assert(std::abs(effective(1.f,v.size)-v.ratio)<1e-6f);
        float last=0;
        for(int base=10;base<=100;++base) {
            const float x=effective(base*.01f,v.size);
            assert(x>=.01f && x<=base*.01f+1e-6f && x>=last);last=x;
            assert(std::abs(x/base/.01f-v.ratio)<1e-5f);
        }
        previous=v.ratio;
    }
    assert(effective(.5f,0)==.5f);
    assert(std::abs(effective(.5f,256)-.4f)<1e-6f);
    assert(std::abs(effective(.4f,256)-.32f)<1e-6f);
    assert(effective(.5f,640)==.5f && effective(.4f,640)==.4f);
    assert(std::abs(effective(.1f,256)-.08f)<1e-6f);
    assert(ratioForSize(160)==.8f && ratioForSize(224)==.8f);
    assert(std::abs(ratioForSize(304)-.83f)<1e-6f);
    assert(std::abs(ratioForSize(624)-.96f)<1e-6f);
    assert(ratioForSize(672)==1.f && ratioForSize(1280)==1.f);
    assert(effective(.42f,640)==.42f);
    assert(inferenceFloor(.12f,true)==.12f);
    assert(inferenceFloor(.5f,true)==.36f);
    assert(inferenceFloor(.5f,false)==.5f);
    assert(accepts(.15f,1,4,.12f));
    assert(!accepts(.35f,4,4,.12f));
    assert(accepts(.36f,4,4,.5f));
    assert(accepts(.37f,4,4,.5f));
    assert(!accepts(.37f,1,4,.5f));
    std::vector<Truth> truth{{10,10,20,20,0},{50,50,20,20,1}};
    std::vector<Detection> predictions{
        {{10,10,20,20},.9f,0}, // Correct high score.
        {{10,10,20,20},.8f,0}, // Duplicate cannot match twice.
        {{50,50,20,20},.7f,0}, // Wrong class.
        {{50,50,20,20},.3f,1}, // Only recovered at lower thresholds.
    };
    Counts count;evaluate(count,predictions,truth);
    assert(count.tp[49][0]==1 && count.fp[49][0]==2 && count.tp[49][1]==0);
    assert(count.tp[19][1]==1 && count.gt[1]==1);
    auto ref=referenceMatches(predictions,truth);
    assert(ref[0] && !ref[1]);
    Counts kept;evaluate(kept,predictions,truth,nullptr,&ref);
    assert(kept.gt[0]==1 && kept.gt[1]==0 && kept.tp[49][0]==1);
    cv::Rect region(0,0,40,40);
    Counts crop;evaluate(crop,predictions,truth,&region);
    assert(crop.gt[0]==1 && crop.gt[1]==0 && crop.fp[49][0]==1);
    std::cout<<"PASS proportional confidence for all stages, future-size interpolation, fixed .36 crosshair, IoU/class matching and reference counts\n";
}
