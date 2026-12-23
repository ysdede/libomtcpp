// Sender quality selection against libomtnet's OMTSend.Quality / Send / CreateCodec:
// Default follows the highest suggestion of connected video receivers (back to
// SQ when none), a manual quality pins the profile, and disconnects recompute.
#include "wire_peer.h"
#include "vmxcodec.h"
#include <cstdio>
#include <memory>
static void require(bool ok,const char* label) {std::printf("%s %s\n",ok?"PASS":"FAIL",label);if(!ok)throw std::runtime_error(label);}
static void suggest(WirePeer& p,const char* q) {
    std::string xml=std::string(omt::MetadataConstants::SUGGESTED_QUALITY_PREFIX)+"\""+q+"\" />";
    p.command(xml.c_str());
}
int main() try {
    omt::SenderConfig cfg;cfg.bindAddress="127.0.0.1";
    omt::Sender sender(cfg);require(sender.start(),"sender starts");
    std::vector<uint8_t> data(320*176*4,128);
    omt::MediaFrame f{};f.data=data.data();f.dataLength=int(data.size());f.width=320;f.height=176;
    f.stride=320*4;f.codec=omt::Codec::BGRA;f.frameRateN=30;f.frameRateD=1;f.colorSpace=709;
    // This target links the VMX stub, so send() stops at the codec; the profile
    // decision is made before that, which is all these checks look at.
    auto profileAfterSend=[&](int want){return waitUntil([&]{sender.send(f);return sender.getCurrentProfile()==want;});};
    require(sender.getCurrentProfile()==VMX_PROFILE_OMT_SQ,"Default starts at SQ");

    WirePeer a(sender.port());a.command(omt::MetadataConstants::CHANNEL_SUBSCRIBE_VIDEO);
    require(waitUntil([&]{return sender.videoSubscriberCount()==1;}),"video receiver A subscribed");
    suggest(a,"High");
    require(profileAfterSend(VMX_PROFILE_OMT_HQ),"High suggestion selects HQ");
    suggest(a,"Default");
    require(profileAfterSend(VMX_PROFILE_OMT_SQ),"suggestion back to Default returns to SQ");

    {
        WirePeer audioOnly(sender.port());audioOnly.command(omt::MetadataConstants::CHANNEL_SUBSCRIBE_AUDIO);
        audioOnly.command(omt::MetadataConstants::TALLY_PREVIEW);
        require(waitUntil([&]{return sender.hasTallyPreview();}),"audio-only receiver connected");
        suggest(audioOnly,"High");audioOnly.command(omt::MetadataConstants::TALLY_PROGRAM);
        require(waitUntil([&]{return sender.hasTallyProgram();}),"audio-only suggestion delivered");
        for(int i=0;i<5;++i)sender.send(f);
        require(sender.getCurrentProfile()==VMX_PROFILE_OMT_SQ,"audio-only receiver cannot steer video profile");
    }

    suggest(a,"Low");
    require(profileAfterSend(VMX_PROFILE_OMT_LQ),"Low suggestion selects LQ");
    {
        WirePeer b(sender.port());b.command(omt::MetadataConstants::CHANNEL_SUBSCRIBE_VIDEO);
        require(waitUntil([&]{return sender.videoSubscriberCount()==2;}),"video receiver B subscribed");
        suggest(b,"High");
        require(profileAfterSend(VMX_PROFILE_OMT_HQ),"highest of several suggestions wins");
    }
    require(profileAfterSend(VMX_PROFILE_OMT_LQ),"disconnect of the High receiver recomputes to LQ");

    sender.setQuality(omt::Quality::Medium);
    require(sender.getCurrentProfile()==VMX_PROFILE_OMT_SQ,"manual Medium pins SQ");
    suggest(a,"High");
    require(waitUntil([&]{return sender.getBestSuggestedQuality()==omt::Quality::High;}),"High suggestion arrives while manual");
    for(int i=0;i<5;++i)sender.send(f);
    require(sender.getCurrentProfile()==VMX_PROFILE_OMT_SQ,"manual quality ignores suggestions");
    sender.setQuality(omt::Quality::Default);
    require(sender.getCurrentProfile()==VMX_PROFILE_OMT_HQ,"back to Default follows the suggestion at once");
    suggest(a,"Default");
    require(profileAfterSend(VMX_PROFILE_OMT_SQ),"no suggestion left returns to SQ");
    return 0;
}catch(const std::exception& e){std::fprintf(stderr,"FAIL %s\n",e.what());return 1;}
