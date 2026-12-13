#include "BfHarborAudio.h"
#include "BfHarborFX.h"
#include "BfUserSettings.h"
#include "AudioDefines.h"
#include "HAL/PlatformTime.h"

// 短音在混音器创建时合成一次。运行中共用采样，不为每个事件新建声音对象。
namespace
{
// 长音需要留下自然衰减的尾巴，短音及时结束，把播放位置让给后续事件。
float ClipSeconds(EHarborCue Cue)
{
    switch (Cue)
    {
    case EHarborCue::Collapse: return 2.35f;
    case EHarborCue::VictoryStinger:
    case EHarborCue::DefeatStinger: return 1.95f;
    case EHarborCue::RocketBoom: return 1.45f;
    case EHarborCue::FlagCapture:
    case EHarborCue::Report: return .92f;
    case EHarborCue::SmokeHiss: return 1.65f;
    case EHarborCue::Streak: return 1.18f;
    case EHarborCue::Heal: return .88f;
    case EHarborCue::Breath:
    case EHarborCue::Slide: return .65f;
    case EHarborCue::DryFire: return .14f;
    default: return .46f;
    }
}
// 每种短音效只预先生成一次。Samples 数组的每个元素代表一个时刻的振幅，
// 后面通过改变音量、播放进度及随时间减弱的速度，让同一段采样听起来有远近之分。
TArray<float> MakeClip(EHarborCue Cue)
{
    const int32 Count = int32(HarborRate * ClipSeconds(Cue));
    TArray<float> Samples;
    Samples.SetNumUninitialized(Count);
    FHarborNoise Noise;
    Noise.Bits += 7919u * uint32(Cue);
    float Phase = 0.f;
    for (int32 I = 0; I < Count; ++I)
    {
        const float T = float(I) / HarborRate;
        const float White = Noise.Update();
        const float Edge = Noise.Air - Noise.Mid;
        const float Body = Noise.Mid - Noise.Low;
        auto Env = [T](float Damping) { return FMath::Exp(-Damping * T); };
        auto Ring = [&Phase](float Hz) {
            Phase += (2.f * PI / HarborRate) * Hz;
            return FMath::Sin(Phase);
        };
        // 让第二次敲击或和弦中的某个音稍晚响起。短暂渐入可避免波形突变引起杂音。
        const auto Pulse = [T](float Start, float Damping) {
            const float Age = FMath::Max(T - Start, 0.f);
            return FMath::Min(Age * 800.f, 1.f) * FMath::Exp(-Damping * Age);
        };
        const auto Note = [T, &Pulse](float Hz, float Start, float Damping) {
            return Pulse(Start, Damping) * FMath::Sin((2.f * PI * Hz) * (T - Start));
        };
        float V = 0;
        switch (Cue)
        {
            case EHarborCue::Report:
                V = (1.1f*Edge + .35f*White)*Env(93) + 1.25f*Body*Env(30) +
                    (.43f*Ring(74+118*Env(52)) + Noise.Low*2.1f)*Env(18) +
                    Noise.Slow*1.5f*Env(5);
                break;
            case EHarborCue::Stone:
                V = (1.2f*Edge + .6f*White)*Env(140) + 1.2f*Body*Env(37) +
                    .18f*Ring(1170-580*Env(65))*Env(42);
                break;
            case EHarborCue::Collapse:
                V = (.8f*White + Body)*Env(20) + (Noise.Low*1.9f + .24f*Ring(36+41*Env(14)))*Env(4.1f)
                    + 3.7f*Noise.Slow*Env(2.7f) + .5f*Edge*Env(5);
                break;
            case EHarborCue::LeftStep:
            case EHarborCue::RightStep:
            {
                const float Toe = FMath::Max(0.f, T-.062f);
                const float Scuff = FMath::Min(1.f, Toe*310.f)*FMath::Exp(-26.f*Toe);
                V = (Noise.Low*2.5f + .31f*Ring(88+57*Env(39)))*Env(38)
                    + (.48f*Edge+Body)*Env(60) + (.42f*Edge+Noise.Mid*.64f)*Scuff;
                break;
            }
            case EHarborCue::Tag:
                V = .28f*Ring(715+140*Env(47))*Env(29) + .53f*Body*Env(55);
                break;
            case EHarborCue::Crunch:
                V = .88f*Body*Env(15) + Noise.Low*1.5f*Env(8) + Edge*.49f*Env(20);
                break;
            case EHarborCue::KillConfirm:
                // 短促的敲击后接两个上行音。爆头时另外叠上更高、更亮的一对泛音。
                V = .62f*Edge*Env(84) + .48f*Note(880,0,18) + .36f*Note(1320,.046f,13);
                break;
            case EHarborCue::HeadshotKill:
                V = .36f*Note(2112,.018f,15) + .19f*Note(3347,.018f,24) + .43f*Note(2640,.109f,10);
                break;
            case EHarborCue::ReloadClick:
                // 先是金属扣松开，然后是滑动摩擦声。完成时另放一段两次撞击的声音。
                V = (.9f*Edge + .64f*Body)*Env(72) + .26f*Note(1240,0,46)
                    + (.54f*Noise.Mid + .36f*Edge)*Pulse(.052f,12);
                break;
            case EHarborCue::ReloadLatch:
                V = Body*Env(32) + (.7f*White + Body)*Pulse(.065f,64) + .35f*Note(724,.065f,37);
                break;
            case EHarborCue::DryFire:
                V = (1.26f*Edge + .54f*White)*Env(155) + .38f*Note(1640,0,90) + .17f*Note(612,.014f,85);
                break;
            case EHarborCue::Equip:
                V = (.68f*Noise.Mid + Noise.Low)*Env(15) + (.93f*Body + .45f*Edge)*Pulse(.123f,52)
                    + .19f*Note(987,.123f,43);
                break;
            case EHarborCue::Slide:
                // 噪声起伏模拟连续的砂石摩擦，中间加两下短促的磕碰。
                V = (1.4f*Body + .64f*Edge)*(.8f + .2f*FMath::Sin(62.f*T))*Env(3.7f)
                    + .76f*White*(Pulse(.08f,56) + Pulse(.24f,64));
                break;
            case EHarborCue::Vault:
                V = (.68f*White + 1.4f*Body)*Env(59) + .36f*Note(173,0,25)
                    + (.92f*Body + .33f*Edge)*Pulse(.11f,25);
                break;
            case EHarborCue::JumpLand:
                V = (.55f*Ring(57 + 76*Env(40)) + 1.7f*Noise.Low)*Env(17)
                    + (Body + .36f*Edge)*(Env(55) + Pulse(.073f,33));
                break;
            case EHarborCue::FlagCapture:
                V = .34f*Note(523.25f,0,7) + .34f*Note(659.25f,.082f,7) + .38f*Note(784,.164f,5);
                break;
            case EHarborCue::VictoryStinger:
                V = .42f*Note(196,0,2.5f) + .29f*Note(392,0,3) + .31f*Note(494,.135f,3)
                    + .33f*Note(587,.27f,3) + .25f*Note(784,.4f,3);
                break;
            case EHarborCue::DefeatStinger:
                V = .42f*Note(147,0,2.5f) + .29f*Note(440,0,3) + .31f*Note(349,.15f,3)
                    + .36f*Note(294,.31f,3);
                break;
            case EHarborCue::RocketBoom:
                V = (.72f*White + Body)*Env(45) + (.7f*Ring(41 + 117*Env(24)) + 2.4f*Noise.Low)*Env(6)
                    + 3.4f*Noise.Slow*Env(3.4f);
                break;
            case EHarborCue::Heartbeat:
                // 一次心跳包括两个轻柔的低音，间隔由游戏线程根据生命值调整。
                V = .63f*Note(56,0,22) + .39f*Note(67,.16f,26) + Noise.Slow*Pulse(.16f,20);
                break;
            // 前两项用不同节奏区分恢复与补给，投掷音则把短促的金属声与挥动声错开。
            case EHarborCue::Heal:
                V = .42f*Note(330,0,9) + .35f*Note(494,.11f,8) + .43f*Note(659,.27f,6);
                break;
            case EHarborCue::Resupply:
                V = (.7f*Edge + 1.3f*Body)*(Pulse(0,58)+Pulse(.13f,41))
                    + .38f*Note(1185,0,51) + .49f*Note(547,.13f,26);
                break;
            case EHarborCue::PinPull:
                V = .52f*Note(2810,0,31) + .34f*Note(1895,.039f,24)
                    + Edge*Env(71) + (1.6f*Noise.Low + .65f*Body)*Pulse(.13f,12);
                break;
            case EHarborCue::SmokeHiss:
                V = .37f*Note(1390,0,36) + (Edge + .44f*White + .45f*Body)
                    * FMath::Min(1.f, 12.f*T)*Env(2.2f);
                break;
            case EHarborCue::Whiz:
                // 先到达的短脉冲形成爆裂声，随后的滑音从高频快速落下。
                V = (1.2f*White+.91f*Edge)*(Env(370)+Pulse(.006f,250))
                    + (.48f*Ring(540.f+2350.f*Env(21))+.85f*Body)*Pulse(.009f,17);
                break;
            case EHarborCue::Breath:
                V = (1.35f*Body + .4f*Edge + Noise.Low)*FMath::Min(1.f, T*7.f)*Env(6);
                break;
            case EHarborCue::Streak:
                V = .32f*Note(330,0,4) + .35f*Note(494,.047f,4) + .35f*Note(659,.094f,4)
                    + .26f*Note(988,.16f,5) + .29f*Note(1318,.22f,5);
                break;
            case EHarborCue::RadioKey:
                V = Body*(Env(70)+Pulse(.112f,65)) + .32f*Note(1420,.017f,35);
                break;
            case EHarborCue::RadioAlert:
                V = .51f*Body*Env(25) + .43f*Note(820,.012f,18) + .41f*Note(1094,.096f,16);
                break;
            case EHarborCue::Metal:
                V = (.61f*White+Body)*Env(96) + .43f*Note(1921,0,19) + .23f*Note(3224,.014f,15);
                break;
            default: break;
        }
        const float Fade = FMath::Min(1.f, I / 19.f) * FMath::Min(1.f, (Count-I) / 496.f);
        Samples[I] = Fade*V/(1.f + .62f*FMath::Abs(V));
    }
    return Samples;
}
}

FBfHarborMix::FBfHarborMix()
{
    WindB.Bits = 5347543u;
    for (int32 I=0; I<int32(EHarborCue::Count); ++I)
        Clips[I] = MakeClip(EHarborCue(I));
}

void FBfHarborMix::SetVolumes(const FBfUserSettings& Settings)
{
    MasterVolume.store(FMath::Clamp(Settings.MasterVolume, 0.f, 1.f), std::memory_order_relaxed);
    SfxVolume.store(FMath::Clamp(Settings.SfxVolume, 0.f, 1.f), std::memory_order_relaxed);
    AmbienceVolume.store(FMath::Clamp(Settings.AmbienceVolume, 0.f, 1.f), std::memory_order_relaxed);
}

void FBfHarborMix::Trigger(EHarborCue Sound, float Gain, float Balance, float Pitch, float Distance,
             BfWeaponRegistry::FAudio Profile)
{
    if (Gain < .006f) return;
    const float PanAmount = FMath::Clamp(Balance, -.92f, .92f);
    FHarborCue Cue;
    Cue.Sound = Sound;
    Cue.Left = Gain*FMath::Sqrt(.5f-.5f*PanAmount);
    Cue.Right = Gain*FMath::Sqrt(.5f+.5f*PanAmount);
    // 播放速度决定音高，滤波决定明暗。每个采样的衰减比例在入队前只算一次。
    Cue.Pitch = Pitch * Profile.Pitch;
    Cue.Filter = FMath::Clamp(Profile.Filter/(1.f+Distance*.00086f), .1f, 1.f);
    Cue.Falloff = FMath::Exp(-Profile.Decay / HarborRate);
    Cue.Reverb = Profile.Reverb;
    Cue.Delay = FMath::Min(.19f, Distance/34300.f);
    Cue.Submitted = FPlatformTime::Seconds();
    Events.Enqueue(Cue);
}

void FBfHarborMix::Accept(const FHarborCue& Cue)
{
    FVoice* Best = nullptr;
    float Weakest = Cue.Left + Cue.Right;
    for (auto& Voice : Voices)
    {
        if (!Voice.Clip) { Best = &Voice; break; }
        const float Score = (Voice.Cue.Left+Voice.Cue.Right) /
            (1.f+FMath::Max(Voice.Cursor,0.f)*.00032f);
        if (Score < Weakest) { Best = &Voice; Weakest = Score; }
    }
    if (Best)
    {
        Best->Clip = &Clips[int32(Cue.Sound)];
        Best->Cue = Cue;
        Best->Cursor = -Cue.Delay * HarborRate * Cue.Pitch;
        Best->Last = 0;
        Best->Envelope = 1.f;
    }
}

// 一帧立体声包含左右两个采样值，所以输出时用 I*2 和 I*2+1 存放同一时刻的声音。
void FBfHarborMix::Render(int16* Out, int32 Frames)
{
    FHarborCue Cue;
    const double Now = FPlatformTime::Seconds();
    while (Events.Dequeue(Cue))
        if (Now-Cue.Submitted < .25) Accept(Cue);
    const float NearWater = WaterTarget.load(std::memory_order_relaxed);
    const float ShoreSide = WaterPan.load(std::memory_order_relaxed);
    const float Master = MasterVolume.load(std::memory_order_relaxed);
    const float Effects = SfxVolume.load(std::memory_order_relaxed);
    const float Ambience = AmbienceVolume.load(std::memory_order_relaxed);
    for (int32 I=0; I<Frames; ++I)
    {
        // 左右风声独立变化，靠近运河时在相应一侧加入水声。
        if ((Frame & 127u) == 0)
        {
            const float S = float(Frame)/HarborRate;
            Gust = .78f + .17f*FMath::Sin(.56f*S) + .15f*FMath::Sin(1.31f*S+.45f);
            Wash = .61f + .3f*FMath::Sin(2.37f*S+.3f) + .13f*FMath::Sin(4.61f*S);
        }
        ++Frame;
        Water += .00031f*(NearWater-Water);
        Pan += .00031f*(ShoreSide-Pan);
        WindA.Update(); WindB.Update();
        const float Rumble = .075f*(WindA.Slow+WindB.Slow)*Gust;
        const auto Bed = [&](const FHarborNoise& N, float Side) {
            return Rumble + .041f*N.Low*Gust +
                Water*Wash*(1.f+Side*Pan*.6f)*(.040f*N.Mid+.018f*(N.Air-N.Mid));
        };
        float L=0, R=0;
        float SendL=0, SendR=0;
        for (auto& Voice : Voices)
        {
            if (!Voice.Clip) continue;
            const float Cursor = Voice.Cursor;
            Voice.Cursor += Voice.Cue.Pitch;
            if (Cursor < 0.f) continue;
            const int32 Index = int32(Cursor);
            if (Index+1 >= Voice.Clip->Num()) { Voice.Clip = nullptr; continue; }
            const float* Data = Voice.Clip->GetData();
            const float Dry = Data[Index] + (Cursor-Index)*(Data[Index+1]-Data[Index]);
            Voice.Last += (Dry-Voice.Last)*Voice.Cue.Filter;
            const float Sample = Voice.Last * Voice.Envelope;
            Voice.Envelope *= Voice.Cue.Falloff;
            L += Sample * Voice.Cue.Left;
            R += Sample * Voice.Cue.Right;
            // 先按各自的混响权重分出回声。这样同一时间出现的其他声音不受影响。
            SendL += Sample * Voice.Cue.Left * Voice.Cue.Reverb;
            SendR += Sample * Voice.Cue.Right * Voice.Cue.Reverb;
        }
        const float ReflectionL = EchoL[TapL], ReflectionR = EchoR[TapR];
        EchoL[TapL] = .17f*SendR+.22f*ReflectionR;
        EchoR[TapR] = .15f*SendL+.19f*ReflectionL;
        if (++TapL == int32(UE_ARRAY_COUNT(EchoL))) TapL=0;
        if (++TapR == int32(UE_ARRAY_COUNT(EchoR))) TapR=0;
        const auto Limit=[](float V) { return int16(29200.f*V/(1.f+FMath::Abs(V))); };
        // 回声属于音效轨，关闭音效后也不会漏出尾音。风水声单独调节，最后一起乘总音量。
        const float BedL = Bed(WindA,-1), BedR = Bed(WindB,1);
        Out[I*2]   = Limit(Master * (Effects * (L+ReflectionL) + Ambience * BedL));
        Out[I*2+1] = Limit(Master * (Effects * (R+ReflectionR) + Ambience * BedR));
        if (Frame <= uint32(HarborRate))
        {
            InitialPeak = FMath::Max(InitialPeak, FMath::Abs(int32(Limit(L+ReflectionL+BedL))));
            InitialPeak = FMath::Max(InitialPeak, FMath::Abs(int32(Limit(R+ReflectionR+BedR))));
            if (Frame == uint32(HarborRate)) FirstSecondPeak.store(InitialPeak, std::memory_order_relaxed);
        }
    }
}

UBfHarborWave::UBfHarborWave(const FObjectInitializer& Init) : Super(Init)
{
    NumChannels = 2;
    SetSampleRate(HarborRate);
    Duration = INDEFINITELY_LOOPING_DURATION;
    bLooping = true;
    VirtualizationMode = EVirtualizationMode::PlayWhenSilent;
}

int32 UBfHarborWave::GeneratePCMData(uint8* PCMData, const int32 SamplesNeeded)
{
    if (!PCMData || !Mix || SamplesNeeded < 2) return 0;
    const int32 Frames = SamplesNeeded/2;
    Mix->Render(reinterpret_cast<int16*>(PCMData), Frames);
    return Frames * 2 * int32(sizeof(int16));
}
