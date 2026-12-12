// Evaluate the unmodified ONNX exports through the production DirectML detector.
// Matching is score-ordered, class-aware, one-to-one, IoU >= .5 (not mAP).
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "detection.hpp"
#include <array>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <chrono>

namespace fs = std::filesystem;
using Detection = yolos::det::Detection;
constexpr int classes = 9, steps = 90;
struct Truth { float x, y, w, h; int label; };
struct Counts {
    long long frames = 0;
    std::array<long long, classes> gt{};
    std::array<std::array<long long, classes>, steps> tp{}, fp{};
};
struct Model {
    int size;
    std::unique_ptr<yolos::det::YOLODetector> detector;
    // full image, native center crop, 640 reference on the same eligible region.
    Counts counts[5][2];
};
static float overlap(const Detection& d, const Truth& t) {
    const auto& b = d.box;
    float w = std::max(0.f, std::min(float(b.x+b.width), t.x+t.w)-std::max(float(b.x), t.x));
    float h = std::max(0.f, std::min(float(b.y+b.height), t.y+t.h)-std::max(float(b.y), t.y));
    const float area = w*h;
    return area / (b.width*b.height+t.w*t.h-area);
}
static bool inside(const Truth& t, const cv::Rect& region) {
    return t.x >= region.x && t.y >= region.y && t.x+t.w <= region.x+region.width && t.y+t.h <= region.y+region.height;
}
static void evaluate(Counts& out, const std::vector<Detection>& detections,
                     const std::vector<Truth>& truth, const cv::Rect* region = nullptr,
                     const std::vector<bool>* referenceMatched = nullptr) {
    ++out.frames;
    std::vector<bool> eligible(truth.size(), true), used(truth.size(), false);
    for (size_t j=0; j<truth.size(); ++j) {
        eligible[j] = (!region || inside(truth[j], *region)) && (!referenceMatched || (*referenceMatched)[j]);
        if (eligible[j]) ++out.gt[truth[j].label];
    }
    // Detector results are already sorted descending. A lower-score prediction
    // cannot change an earlier match, so a single pass gives all thresholds.
    for (const auto& d : detections) {
        if (d.classId < 0 || d.classId >= classes || !std::isfinite(d.conf)) throw std::runtime_error("Unexpected prediction class/score");
        float best=.5f; int found=-1;
        for (size_t j=0; j<truth.size(); ++j) {
            if (eligible[j] && !used[j] && truth[j].label == d.classId) {
                const float value=overlap(d, truth[j]);
                if (value >= best) { best=value; found=int(j); }
            }
        }
        if (found >= 0) used[found]=true;
        else if (region) {
            // Partial/outside ground-truth objects are ignored, not negatives.
            bool ignored=false;
            for (size_t j=0; j<truth.size(); ++j)
                if (!eligible[j] && truth[j].label==d.classId && overlap(d,truth[j])>=.3f) { ignored=true; break; }
            const float cx=d.box.x+d.box.width*.5f, cy=d.box.y+d.box.height*.5f;
            if (ignored || cx<region->x || cy<region->y || cx>=region->x+region->width || cy>=region->y+region->height) continue;
        }
        for (int k=0; k<steps && d.conf > float(k+1)*.01f; ++k)
            ++(found>=0 ? out.tp[k][d.classId] : out.fp[k][d.classId]);
    }
}
static std::vector<bool> referenceMatches(const std::vector<Detection>& detections,
    const std::vector<Truth>& truth, const cv::Rect* region=nullptr) {
    std::vector<bool> matched(truth.size(),false);
    for(const auto& d:detections) {
        if(d.conf<=.5f) continue;
        float best=.5f;int found=-1;
        for(size_t j=0;j<truth.size();++j) if(!matched[j] && truth[j].label==d.classId && (!region || inside(truth[j],*region))) {
            const float value=overlap(d,truth[j]);
            if(value>=best) {best=value;found=int(j);}
        }
        if(found>=0) matched[found]=true;
    }
    return matched;
}
static std::vector<Truth> readTruth(fs::path path, const cv::Mat& image) {
    path.replace_extension(L".txt");
    std::ifstream input(path);
    if (!input) throw std::runtime_error("Missing label: "+path.string());
    std::vector<Truth> result;
    std::string line;
    while (std::getline(input,line)) {
        if (line.find_first_not_of(" \t\r\n")==std::string::npos) continue;
        std::istringstream row(line); int c; double x,y,w,h; std::string extra;
        if (!(row>>c>>x>>y>>w>>h) || row>>extra || c<0 || c>=classes ||
            !std::isfinite(x+y+w+h) || x<0 || y<0 || x>1 || y>1 || w<=0 || h<=0 || w>1 || h>1)
            throw std::runtime_error("Invalid YOLO label: "+path.string());
        result.push_back({float((x-w/2)*image.cols),float((y-h/2)*image.rows),float(w*image.cols),float(h*image.rows),c});
    }
    return result;
}
static unsigned splitHash(const fs::path& path) {
    unsigned hash=2166136261u;
    for (auto c : path.filename().u8string()) { hash ^= static_cast<unsigned char>(c); hash *= 16777619u; }
    return hash;
}
static void save(const fs::path& prefix, const std::vector<Model>& models, size_t done, size_t total, double seconds, float nms) {
    std::ofstream out(fs::path(prefix.wstring()+L".csv"));
    out << "size,mode,split,threshold,class,frames,gt,tp,fp\n" << std::fixed << std::setprecision(2);
    const char* modes[]{"full","crop","crop_ref640","full_keep640","crop_keep640"};
    for (const auto& m:models) for (int mode=0; mode<5; ++mode) for (int split=0; split<2; ++split) {
        const auto& v=m.counts[mode][split];
        for (int k=0;k<steps;++k) for (int c=0;c<classes;++c)
            out<<m.size<<','<<modes[mode]<<','<<(split?"check":"calibration")<<','
               <<float(k+1)*.01f<<','<<c<<','<<v.frames<<','<<v.gt[c]<<','<<v.tp[k][c]<<','<<v.fp[k][c]<<'\n';
    }
    std::ofstream status(fs::path(prefix.wstring()+L".status.json"));
    status<<"{\"processed\":"<<done<<",\"total\":"<<total<<",\"seconds\":"<<seconds<<",\"nms_iou\":"<<nms
          <<",\"match_iou\":0.5,\"max_detections\":99,\"minimum_confidence\":0.01,\"complete\":"<<(done==total?"true":"false")<<"}\n";
}
int wmain(int argc,wchar_t** argv) {
    if (argc<4) { std::cerr<<"Usage: calibrate_confidence MODEL_DIR VAL_DIR OUTPUT_PREFIX [LIMIT=0] [NMS=.25]\n"; return 2; }
    try {
        cv::setNumThreads(1);
        fs::path modelsDir(argv[1]), val(argv[2]), prefix(argv[3]);
        const int limit=argc>4?std::stoi(argv[4]):0;
        const float nms=argc>5?std::stof(argv[5]):.25f;
        if (limit<0 || !(nms>0 && nms<1)) throw std::runtime_error("Invalid arguments");
        fs::create_directories(prefix.parent_path());
        std::vector<fs::path> all, paths;
        for (const auto& e:fs::directory_iterator(val)) if(e.is_regular_file()) {
            auto ext=e.path().extension().wstring(); std::transform(ext.begin(),ext.end(),ext.begin(),towlower);
            if(ext==L".jpg" || ext==L".png" || ext==L".jpeg" || ext==L".bmp") all.push_back(e.path());
        }
        std::sort(all.begin(),all.end());
        const size_t count=limit?std::min(size_t(limit),all.size()):all.size();
        if (!count) throw std::runtime_error("Empty dataset");
        std::ofstream manifest(fs::path(prefix.wstring()+L".manifest.txt"));
        for (size_t i=0;i<count;++i) {
            paths.push_back(all[count==1?0:i*(all.size()-1)/(count-1)]);
            const auto name=paths.back().u8string(); manifest.write(reinterpret_cast<const char*>(name.data()),name.size()); manifest<<'\n';
        }
        manifest.close();
        std::vector<Model> models;
        for(int size=256;size<=640;size+=32) {
            Model m; m.size=size;
            m.detector=std::make_unique<yolos::det::YOLODetector>(modelsDir/(std::to_wstring(size)+L".onnx"),L"",true);
            if(m.detector->isDynamicInputShape() || m.detector->getInputShape()!=cv::Size(size,size)) throw std::runtime_error("Model size mismatch");
            m.detector->setMaxDetections(99);
            const cv::Mat warm(size,size,CV_8UC3,cv::Scalar(114,114,114));
            m.detector->detectBorrowed(warm,.01f,nms);
            models.push_back(std::move(m));
        }
        const auto start=std::chrono::steady_clock::now();
        for(size_t i=0;i<paths.size();++i) {
            std::ifstream input(paths[i],std::ios::binary);
            std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(input)),{});
            cv::Mat image=cv::imdecode(bytes,cv::IMREAD_COLOR);
            if(image.empty()) throw std::runtime_error("Image decode failed");
            auto truth=readTruth(paths[i],image);
            const int split=splitHash(paths[i])%5==0;
            // Crop comparison uses only source images >=640 in both dimensions.
            // It never enlarges a smaller validation image to invent context.
            std::vector<Detection> refFull=models.back().detector->detectBorrowed(image,.01f,nms);
            const auto fullMatched=referenceMatches(refFull,truth);
            std::vector<Detection> ref;
            if(image.cols>=640 && image.rows>=640) {
                const int x=(image.cols-640)/2,y=(image.rows-640)/2;
                if(image.cols==640 && image.rows==640) ref=refFull;
                else ref=models.back().detector->detectBorrowed(image(cv::Rect(x,y,640,640)),.01f,nms);
                for(auto& d:ref) { d.box.x+=x; d.box.y+=y; }
            }
            for(auto& m:models) {
                const auto& detections=m.size==640?refFull:m.detector->detectBorrowed(image,.01f,nms);
                evaluate(m.counts[0][split],detections,truth);
                evaluate(m.counts[3][split],detections,truth,nullptr,&fullMatched);
                if(image.cols<640 || image.rows<640) continue;
                const int x=(image.cols-m.size)/2,y=(image.rows-m.size)/2;
                const cv::Rect safe(x+16,y+16,m.size-32,m.size-32);
                std::vector<Detection> cropped;
                if(m.size==640) cropped=ref;
                else {
                    cropped=m.detector->detectBorrowed(image(cv::Rect(x,y,m.size,m.size)),.01f,nms);
                    for(auto& d:cropped) { d.box.x+=x; d.box.y+=y; }
                }
                evaluate(m.counts[1][split],cropped,truth,&safe);
                evaluate(m.counts[2][split],ref,truth,&safe);
                const auto cropMatched=referenceMatches(ref,truth,&safe);
                evaluate(m.counts[4][split],cropped,truth,&safe,&cropMatched);
            }
            if((i+1)%512==0 || i+1==paths.size()) {
                const double elapsed=std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
                save(prefix,models,i+1,paths.size(),elapsed,nms);
                std::cout<<"PROGRESS "<<i+1<<'/'<<paths.size()<<" elapsed_s="<<elapsed<<std::endl;
            }
        }
    } catch(const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
}
