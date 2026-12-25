#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3d10.h>
#include <wrl/client.h>
#include "nvEncodeAPI.h"
#include <cstdio>
#include <vector>
#include <deque>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <algorithm>
#include <stdexcept>
#include <string>
#include <atomic>
#include <memory>
using Microsoft::WRL::ComPtr;
static void dx(HRESULT hr){if(FAILED(hr))throw std::runtime_error("DirectX="+std::to_string((unsigned long)hr));}
static void nv(NVENCSTATUS status){if(status!=NV_ENC_SUCCESS)throw std::runtime_error("NVENC="+std::to_string(status));}
static long long tick(){LARGE_INTEGER value;QueryPerformanceCounter(&value);return value.QuadPart;}
#include "NvEncoder.h"
#include "TransportStream.h"
static void require(bool value,const char* message){if(!value)throw std::runtime_error(message);}
int WINAPI wWinMain(HINSTANCE,HINSTANCE,PWSTR,int){
    SetErrorMode(SEM_FAILCRITICALERRORS|SEM_NOGPFAULTERRORBOX);
    try{
        ComPtr<ID3D11Device> device;ComPtr<ID3D11DeviceContext> context;
        dx(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,nullptr,0,D3D11_SDK_VERSION,&device,nullptr,&context));
        ComPtr<ID3D10Multithread> threaded;dx(context.As(&threaded));threaded->SetMultithreadProtected(TRUE);
        LARGE_INTEGER hz;QueryPerformanceFrequency(&hz);int64_t epoch=(int64_t)(tick()*10000000.0/hz.QuadPart);
        auto image=[&](unsigned char y){std::vector<unsigned char> pixels(256*256*3/2,128);std::fill(pixels.begin(),pixels.begin()+256*256,y);
            D3D11_TEXTURE2D_DESC desc={};desc.Width=desc.Height=256;desc.ArraySize=desc.MipLevels=1;desc.Format=DXGI_FORMAT_NV12;desc.SampleDesc.Count=1;
            D3D11_SUBRESOURCE_DATA data={pixels.data(),256,0};ComPtr<ID3D11Texture2D> texture;dx(device->CreateTexture2D(&desc,&data,&texture));return texture;};
        auto white=image(235),black=image(16);TransportStream transport;std::vector<ImageTiming> timings;
        std::mutex gate;std::condition_variable changed;bool entered=false,release=false;
        std::atomic<int> delivered=0;
        Encoder encoder(device.Get(),256,256,120,(double)hz.QuadPart,
            [&](const unsigned char* bytes,size_t size,uint64_t pts,bool key,const std::atomic<bool>& cancelled){
                {std::unique_lock<std::mutex> lock(gate);entered=true;changed.notify_all();while(!release&&!cancelled)changed.wait_for(lock,std::chrono::milliseconds(5));}
                Sleep(15);transport.frame(bytes,size,pts,key,&cancelled);delivered++;
            },true,epoch,
            [&](ImageTiming value){timings.push_back(value);});
        std::fprintf(stderr,"integration: encoder initialized\n");
        ImageStamp selected{7,epoch-200000,epoch-150000,epoch-100000};
        for(uint64_t i=0;i<6;i++)encoder.submitPrepared(context.Get(),i,120,i*10000000/120,i==0,[&](ID3D11Texture2D* destination){context->CopyResource(destination,white.Get());return selected;});
        std::atomic<bool> inputsIdle=false;std::exception_ptr idleFailure;
        std::thread waiter([&]{try{encoder.waitInputsIdle();{std::lock_guard<std::mutex> lock(gate);inputsIdle=true;}}catch(...){{std::lock_guard<std::mutex> lock(gate);idleFailure=std::current_exception();}}changed.notify_all();});
        std::atomic<bool> outputIdle=false;std::exception_ptr drainFailure;
        std::thread drainWaiter([&]{try{encoder.waitIdle();{std::lock_guard<std::mutex> lock(gate);outputIdle=true;}}catch(...){{std::lock_guard<std::mutex> lock(gate);drainFailure=std::current_exception();}}changed.notify_all();});
        bool independent=false,drainBlocked=false;
        {std::unique_lock<std::mutex> lock(gate);changed.wait_for(lock,std::chrono::seconds(2),[&]{return entered;});
            independent=changed.wait_for(lock,std::chrono::milliseconds(200),[&]{return inputsIdle.load()||idleFailure!=nullptr;});
            drainBlocked=!changed.wait_for(lock,std::chrono::milliseconds(50),[&]{return outputIdle.load()||drainFailure!=nullptr;});release=true;}
        changed.notify_all();waiter.join();drainWaiter.join();if(idleFailure)std::rethrow_exception(idleFailure);if(drainFailure)std::rethrow_exception(drainFailure);
        require(independent,"FAIL: slow transport retained completed NVENC input slots");
        require(drainBlocked&&outputIdle,"FAIL: warmup drain completed before receiver consumed packets");
        selected={8,epoch-50000,epoch-40000,epoch-30000};
        for(uint64_t i=6;i<12;i++)encoder.submitPrepared(context.Get(),i,120,i*10000000/120,false,[&](ID3D11Texture2D* destination){context->CopyResource(destination,black.Get());return selected;});
        std::fprintf(stderr,"integration: frames submitted\n");encoder.finish();std::fprintf(stderr,"integration: encoder finished\n");
        require(delivered==12,"FAIL: encoder finish returned before compressed packet tail");
        require(timings.size()==12,"FAIL: selected source stamps not associated with output PTS");
        for(size_t i=0;i<timings.size();i++)require(timings[i].pts==i*10000000/120&&timings[i].sequence==(i<6?7U:8U),"FAIL: output selected stamp or PTS changed");
        require(encoder.imageTimings().count==12,"FAIL: output timing aggregates missing");

        // Codec parsing and hardware capability query.
        VideoCodec parsedCodec=VideoCodec::H264;
        require(parseVideoCodec(L"h264",parsedCodec)&&parsedCodec==VideoCodec::H264,"FAIL: parse h264");
        require(parseVideoCodec(L"HEVC",parsedCodec)&&parsedCodec==VideoCodec::Hevc,"FAIL: parse HEVC");
        require(parseVideoCodec(L"Av1",parsedCodec)&&parsedCodec==VideoCodec::Av1,"FAIL: parse AV1");
        require(!parseVideoCodec(L"vp9",parsedCodec)&&!parseVideoCodec(L"",parsedCodec),"FAIL: invalid codec accepted");

        const auto codecs=Encoder::queryCodecs(device.Get());
        require(codecs.size()==3,"FAIL: expected 3 codec capability entries");
        require(codecs[0].codec==VideoCodec::H264&&codecs[0].supported&&codecs[0].maxWidth>=256&&codecs[0].maxWidth<=4096,"FAIL: unexpected H.264 caps");
        require(codecs[1].codec==VideoCodec::Hevc,"FAIL: missing HEVC capability entry");
        require(codecs[2].codec==VideoCodec::Av1,"FAIL: missing AV1 capability entry");

        // TransportStream rejects unsupported/AV1 stream types cleanly.
        bool tsRejectedAv1=false;
        try{TransportStream invalidTs(0);}
        catch(const std::invalid_argument&){tsRejectedAv1=true;}
        require(tsRejectedAv1,"FAIL: legacy TransportStream did not reject unsupported stream type");

        // Verify HEVC hardware encode and PMT stream_type 0x24 when supported.
        bool hevcTested=false;
        if(codecs[1].supported){
            require(codecs[1].maxWidth>=256&&codecs[1].maxWidth<=8192&&codecs[1].maxHeight>=256&&codecs[1].maxHeight<=8192,"FAIL: unexpected HEVC caps");
            HANDLE readPipe=nullptr,writePipe=nullptr;
            require(CreatePipe(&readPipe,&writePipe,nullptr,4*1024*1024)!=0,"FAIL: HEVC TS pipe failed");
            HANDLE originalOut=GetStdHandle(STD_OUTPUT_HANDLE);
            SetStdHandle(STD_OUTPUT_HANDLE,writePipe);
            TransportStream hevcTransport(TransportStream::streamTypeHevc);
            SetStdHandle(STD_OUTPUT_HANDLE,originalOut);
            std::atomic<int> hevcPackets=0,hevcKeyframes=0;
            {
                Encoder hevcEncoder(device.Get(),256,256,60,(double)hz.QuadPart,
                    [&](const unsigned char* bytes,size_t size,uint64_t pts,bool key,const std::atomic<bool>& cancelled){
                        hevcTransport.frame(bytes,size,pts,key,&cancelled);
                        hevcPackets++;
                        if(key)hevcKeyframes++;
                    },true,epoch,{},VideoCodec::Hevc);
                for(uint64_t i=0;i<6;i++)
                    hevcEncoder.submit(context.Get(),i<3?white.Get():black.Get(),(int)i,60,i*10000000/60,i==0);
                hevcEncoder.finish();
            }
            CloseHandle(writePipe);
            std::vector<unsigned char> tsBytes;
            unsigned char buf[4096];DWORD got=0;
            while(ReadFile(readPipe,buf,sizeof(buf),&got,nullptr)&&got>0)tsBytes.insert(tsBytes.end(),buf,buf+got);
            CloseHandle(readPipe);
            require(hevcPackets==6&&hevcKeyframes>=1,"FAIL: HEVC encoder did not produce expected packets/keyframe");
            require(tsBytes.size()>=376&&tsBytes.size()%188==0,"FAIL: HEVC TS output misaligned");
            bool foundHevcPmt=false;
            for(size_t offset=0;offset+188<=tsBytes.size();offset+=188){
                const int pid=((tsBytes[offset+1]&0x1f)<<8)|tsBytes[offset+2];
                if(pid==0x20&&tsBytes[offset]==0x47&&tsBytes[offset+5]==0x02&&tsBytes[offset+17]==TransportStream::streamTypeHevc){
                    foundHevcPmt=true;break;
                }
            }
            require(foundHevcPmt,"FAIL: HEVC TS PMT missing stream_type 0x24");
            if(codecs[1].maxWidth>=5120&&codecs[1].maxHeight>=1440){
                std::vector<unsigned char> widePixels(5120*1440*3/2,128);
                D3D11_TEXTURE2D_DESC wideDesc={};wideDesc.Width=5120;wideDesc.Height=1440;wideDesc.ArraySize=wideDesc.MipLevels=1;wideDesc.Format=DXGI_FORMAT_NV12;wideDesc.SampleDesc.Count=1;
                D3D11_SUBRESOURCE_DATA wideData={widePixels.data(),5120,0};ComPtr<ID3D11Texture2D> wideTex;
                dx(device->CreateTexture2D(&wideDesc,&wideData,&wideTex));
                std::atomic<int> widePackets=0;
                Encoder wideHevc(device.Get(),5120,1440,60,(double)hz.QuadPart,
                    [&](const unsigned char*,size_t,uint64_t,bool,const std::atomic<bool>&){widePackets++;},true,epoch,{},VideoCodec::Hevc);
                wideHevc.submit(context.Get(),wideTex.Get(),0,60,0,true);
                wideHevc.finish();
                require(widePackets==1,"FAIL: 5120x1440 HEVC encode failed");
            }
            hevcTested=true;
        }
        if(!codecs[2].supported){
            bool av1Rejected=false;
            try{Encoder av1Encoder(device.Get(),256,256,60,(double)hz.QuadPart,{},true,epoch,{},VideoCodec::Av1);}
            catch(const std::runtime_error& error){av1Rejected=std::string(error.what()).find("AV1")!=std::string::npos;}
            require(av1Rejected,"FAIL: unsupported AV1 codec was not rejected");
        }
        std::fprintf(stderr,"{\"frames\":12,\"selectedStampPerPts\":true,\"inputsReleasedBeforeTransport\":true,\"hevcTested\":%s,\"hevcMax\":%u,\"av1Supported\":%s}\n",
            hevcTested?"true":"false",codecs[1].maxWidth,codecs[2].supported?"true":"false");return 0;
    }catch(const std::exception& error){std::fprintf(stderr,"%s\n",error.what());return 1;}
}
