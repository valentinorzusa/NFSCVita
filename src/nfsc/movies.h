#ifndef NFSC_MOVIES_H_
#define NFSC_MOVIES_H_

// Hardware-accelerated movie playback for Need for Speed Carbon on PS Vita using SceAvPlayer.
// Converts Carbon's MoviePlayer (0x00a97bb4: sub_595210 Play, sub_58d670 Step, sub_57f1e0 Stop) to decode
// pre-converted H.264/AAC .mp4 files via the Vita's VPU hardware decoder and sample the decoded NV12/NV21 frames
// directly on GXM through Carbon's own MovieTexture (0x00a97bf0) and FEng quad renderer (sub_598d00).

namespace nfsc
{
namespace movies
{

void configure();
void shutdown();
bool isPlaying();

}
}

#endif // NFSC_MOVIES_H_
