#include "BfHarborDistrict.h"

#include "BfBattlefield.h"
#include "BfHarborPalette.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/PointLightComponent.h"
#include "Components/TextRenderComponent.h"
#include "Materials/MaterialInstanceDynamic.h"

void BfBattlefield::BuildHarborDistrict(FBfBattlefieldBuilder& Scene, FBfHarborPalette& Palette)
{
    // 只在切入港区时执行一次，装饰组件跟随地图根节点一起释放。
    Palette.Water->AddInstance(Box({0,0,-44},{12800,796,30}));
    Palette.BridgeStone->AddInstance(Box({0,0,-185},{52000,52000,110}));
    // 给出两端就能搭一根梁。两点的中点决定梁的位置，连线决定长度和朝向。
    auto Girder=[&](UInstancedStaticMeshComponent* Group,FVector A,FVector B,double Width) {
        const FVector D=B-A;
        Group->AddInstance(Box((A+B)*.5,{D.Size(),Width,Width},D.Rotation()));
    };
    // 用一串短梁拼出下垂的缆线，两端保持原来的高度，中间一段下垂最多。
    auto Cable=[&](FVector A,FVector B,double Sag,double Gauge) {
        FVector Last=A;
        for(int I=1;I<=9;++I) {
            const double T=I/9.;
            const FVector Q=A+(B-A)*T-FVector(0,0,4.*Sag*T*(1.-T));
            Girder(Palette.Iron,Last,Q,Gauge); Last=Q;
        }
    };
    auto* Bollard=Scene.MakeBatch(TEXT("Bollards"),Scene.CylinderMesh,Scene.MakePaint({.052f,.062f,.06f}));
    auto* Pipes=Scene.MakeBatch(TEXT("Downpipes"),Scene.CylinderMesh,Scene.MakePaint({.15f,.15f,.145f}));
    auto* Gold=Scene.MakeBatch(TEXT("LanternLenses"),Scene.SphereMesh,Scene.MakePaint({6.f,2.95f,.87f},true));
    auto* Sash=Scene.PaintBatch(TEXT("CreamSashes"),{.39f,.38f,.31f});
    auto* Canopy=Scene.PaintBatch(TEXT("OxideCanvas"),{.255f,.059f,.029f});
    auto* Teal=Scene.PaintBatch(TEXT("BottleGreen"),{.028f,.082f,.068f});
    auto* Char=Scene.PaintBatch(TEXT("Charcoal"),{.028f,.023f,.021f});
    auto* Shale=Scene.MakeBatch(TEXT("LooseShingle"),Scene.SphereMesh,Scene.MakePaint({.09f,.08f,.065f}));
    // 发光材质让灯罩看起来明亮，这里给部分路灯加上点光源，照亮附近的路面。
    const auto LampLight=[&](FVector P,float Power,FLinearColor Hue,float Radius) {
        auto* L=Component<UPointLightComponent>(Scene.Owner,Scene.Root);
        L->SetRelativeLocation(P); L->SetCastShadows(false); L->SetLightColor(Hue);
        L->SetIntensity(Power); L->SetAttenuationRadius(Radius); L->SetSourceRadius(13.f);
        L->RegisterComponent();
    };
    // 切换坐标的正负号，就能用同一段代码在河道两边铺路、铺轨和放置路灯。
    for(int Side : {-1,1}) {
        // The outside pavement begins beyond the simulation bank at +/-38 m.
        Palette.BridgeStone->AddInstance(Box({0,Side*5100.,-53},{14000,2600,105}));
        Palette.Road->AddInstance(Box({Side*5450.,0,-52},{2500,12800,104}));
        Palette.DarkBrick->AddInstance(Box({0,Side*427.,-54},{11300,54,103}));
        for(int X=-5475;X<5600;X+=150)
            Palette.Concrete->AddInstance(Box({double(X),Side*422.,3.},{148,42,12}));
        for(int Rail : {-1,1}) {
            const double TrackY=Side*1300.+Rail*71.;
            Palette.Iron->AddInstance(Box({0,TrackY,2.25},{10000,10,2.4}));
            Palette.Zinc->AddInstance(Box({0,TrackY,3.65},{10000,4.1,1.2}));
            for(int X=-4700;X<4900;X+=265) Palette.Iron->AddInstance(Box({double(X),TrackY,3.5},{14,15,1.9}));
        }
        for(int X=-4500;X<=4500;X+=750) {
            if(FMath::Abs(X)<600 || (FMath::Abs(X)>2880 && FMath::Abs(X)<3980)) continue;
            const FVector P(X+Side*66.,Side*433.,3.);
            Bollard->AddInstance(Box(P+FVector(0,0,17),{20,20,34}));
            Bollard->AddInstance(Box(P+FVector(0,0,34),{31,31,9}));
            Bollard->AddInstance(Box(P+FVector(0,0,4),{34,34,9}));
        }
        for(int X=-4200;X<5400;X+=1200) {
            const FVector P(X+Side*80.,Side*1558.,2.);
            Palette.Iron->AddInstance(Box(P,{67,34,2}));
            for(int Gap=-3;Gap<=3;++Gap) Palette.Zinc->AddInstance(Box(P+FVector(Gap*8.,0,1.4),{3,31,1}));
            // Slender quay lamps and pole-mounted tram catenary at the road edge.
            const FVector Pole(X+Side*35.,Side*744.,1.);
            Palette.Prop(TEXT("street_lamp_01"),Pole,Side>0 ? -90.:90.,1.10);
            Gold->AddInstance(Box(Pole+FVector(0,-Side*12.,378.),{16,16,20}));
            if(X==-1800 || X==1800) LampLight(Pole+FVector(0,-Side*26.,356.),2600,{1,.56f,.22f},460);
            if((X+4200)%2400==0) {
                const FVector Joint(X*1.,Side*1650.,565.);
                Pipes->AddInstance(Box(Joint-FVector(0,0,282.),{12,12,564}));
                Girder(Palette.Iron,Joint,Joint-FVector(0,Side*402.,10),6);
                Girder(Palette.Iron,Joint-FVector(0,0,129),Joint-FVector(0,Side*200.,6),4);
                if(X<3000) {
                    const FVector Start=Joint-FVector(0,Side*350.,12);
                    Cable(Start,Start+FVector(2400,0,0),31,1.7);
                    Cable(Joint,Joint+FVector(2400,0,0),69,2.1);
                }
            }
        }
        // A brick and stone parapet supports the ends of each bridge.
        // 从地图记录的桥面边界取出两侧的位置，让装饰石柱对齐桥头。
        for(const FBox2D& Bridge : Scene.BridgeBounds) {
            const double X=Side<0?Bridge.Min.X:Bridge.Max.X;
            for(int End:{-1,1}) {
                const FVector P(X,End*432.,2.);
                Palette.Concrete->AddInstance(Box(P+FVector(0,0,27),{39,47,54}));
                Palette.Pale->AddInstance(Box(P+FVector(0,0,58),{46,53,8}));
                Palette.Iron->AddInstance(Box(P+FVector(0,0,66),{31,31,8}));
            }
        }
        // Art-directed clutter at the ends of streets and near authored covers.
        for(int I=0;I<5;++I) {
            const double X=-3900+I*1692+Side*160;
            Palette.Prop(TEXT("painted_wooden_bench"),{X,Side*3670.,1},Side>0?0:180);
            Palette.Prop(TEXT("fire_hydrant"),{X+192.,Side*3714.,1},Side*91.,1.14);
            Palette.Prop(TEXT("wooden_crate_01"),{X+336.,Side*3750.,1},Side*16.,1.32);
            Palette.Prop(TEXT("barrel_03"),{X+420.,Side*3800.,1},Side*33.);
            Palette.Prop(TEXT("barrel_03"),{X+470.,Side*3850.,1},Side*7.,.96);
        }
        Palette.Prop(TEXT("dead_tree_trunk"),{-900.*Side,Side*3590.,2},Side*21.,1.14);
        for(int X : {-4090,-3110,-1070,1120,2790,4150}) {
            const double Y=Side*Palette.Rnd.FRandRange(480,625);
            Palette.Prop(TEXT("wooden_crate_01"),{X*1.,Y,2},Palette.Rnd.FRandRange(-21,21),.87);
            if(FMath::Abs(X)>3000) Palette.Prop(TEXT("barrel_03"),{X+72.,Y,1},X*.39,.86);
        }
    }
    // Broken brick, gravel, chips of render and splintered timber collect in irregular
    // islands, especially at the bases of façades. Instancing keeps draw calls bounded.
    // 在指定位置周围撒碎砖和石子。把随机数平方后再算距离，碎块就会更多地聚在中心。
    auto Scatter=[&](FVector P,double Radius,int N) {
        for(int I=0;I<N;++I) {
            const double A=Palette.Rnd.FRandRange(-PI,PI), D=Radius*FMath::Square(Palette.Rnd.FRand());
            const double L=Palette.Rnd.FRandRange(3,24)*(1.-.55*D/Radius);
            const FVector At=P+FVector(D*FMath::Cos(A),D*FMath::Sin(A),L*.096+Palette.Rnd.FRandRange(0,2.5));
            if(FMath::Abs(At.Y)<414 && FMath::Abs(At.X)>530) continue;
            auto* Bits=I%7==0 ? Palette.Brick : I%5==0 ? Palette.DarkBrick : I%3==0 ? Palette.Concrete : Shale;
            Bits->AddInstance(Box(At,FVector(L,L*Palette.Rnd.FRandRange(.27f,.85f),L*Palette.Rnd.FRandRange(.16f,.46f)),
                FRotator(Palette.Rnd.FRandRange(-18,18),Palette.Rnd.FRandRange(-180,180),Palette.Rnd.FRandRange(-24,24))));
        }
        if(N>44) for(int I=0;I<3;++I)
            Palette.Timber->AddInstance(Box(P+FVector(I*12.,I*7.,4.+I*1.4),{Palette.Rnd.FRandRange(40,138),8.,4.},FRotator(4,Palette.Rnd.FRandRange(-70,90),I*6.)));
    };
    // 先在掩体和建筑轮廓的两个对角附近堆碎石，再往街面零散地补几堆。
    for(const auto& Bound:Scene.MapFootprints) {
        const FVector2D Corner=Bound.Min;
        Scatter(FVector(Corner.X-10,Corner.Y-15,1.1),125,39);
        Scatter(FVector(Bound.Max.X+6,Bound.Max.Y+7,1.1),136,48);
    }
    for(int I=0;I<62;++I)
        Scatter(FVector(Palette.Rnd.FRandRange(-4140,4140),(I%2?1.:-1.)*Palette.Rnd.FRandRange(540,3680),1.1),Palette.Rnd.FRandRange(58,200),Palette.Rnd.RandRange(13,54));
    Scatter({-2180,-1430,1.1},155,69); Scatter({-1850,-785,1.1},126,56);
    // Four continuous streets of distinct narrow houses with divided lights, shutters,
    // cornices, tiled roofs, loading doors and interrupted rows of chimney pots.
    // 每次拼出一栋沿街房屋。楼层数随机选取，房屋编号决定墙面材质和破损样式。
    auto House=[&](FVector Origin,double Azimuth,int Index) {
        const FRotator Turn(0,Azimuth,0);
        // 先以房屋为基准摆放门窗，再统一旋转和平移，同一套布局就能朝向不同街道。
        const auto Local=[&](FVector P){return Origin+Turn.RotateVector(P);};
        const auto Add=[&](UInstancedStaticMeshComponent* Batch,FVector At,FVector Size,double Tilt=0.) {
            Batch->AddInstance(Box(Local(At),Size,FRotator(Tilt,Azimuth,0)));
        };
        const int Stories=Palette.Rnd.RandRange(3,5);
        const double W=Palette.Rnd.FRandRange(695,746),H=Stories*282.+54,Depth=810.;
        const bool Damaged=Index%7==2;
        auto* Wall=Index%7==0?Palette.Pale:Index%6==1?Palette.Slate:Index%4==0?Palette.DarkBrick:Palette.Brick;
        auto* Trim=Index%3?Sash:Palette.Zinc;
        Add(Wall,{0,Depth*.5,H*.5},{W,Depth,H});
        Add(Palette.DarkBrick,{0,-3,39},{W+9,13,78});
        for(int Sign:{-1,1}) {
            Add(Palette.Concrete,{Sign*(W*.5-16),-5,H*.5},{23,14,H});
            Add(Pipes,{Sign*(W*.5-37),-16,H*.50},{8,8,H});
            if(!Damaged || Sign<0) Add(Palette.Roof,{Sign*W*.25,Depth*.5,H+97},{W*.59,Depth+75,23},-Sign*27.);
            for(int J=0;J<2;++J) Add(Palette.Brick,{Sign*(W*.32+J*38.),Depth*(Sign>0?.22:.8),H+112},{34,45,224});
            Add(Palette.Concrete,{Sign*(W*.32+19),Depth*(Sign>0?.22:.8),H+226},{91,61,12});
            Add(Pipes,{Sign*(W*.32+19),Depth*(Sign>0?.22:.8),H+249},{24,24,40});
        }
        for(int Step=0;Step<6;++Step) {
            const double Width=W-95.-Step*98.;
            if(!Damaged || Step<3) {
                Add(Wall,{0,15,H+Step*34.+17},{Width,31,34});
                if(Index%3==1) Add(Trim,{0,13,H+Step*34.+34},{Width+13,45,6});
            }
        }
        Add(Trim,{0,-12,H-5},{W+38,37,19});
        Add(Palette.Iron,{0,-18,H-18},{W+41,32,7});
        Add(Palette.Iron,{0,-4,H+72},{76,9,103});
        Add(Trim,{0,-10,H+72},{5,7,103});
        // 从二楼开始逐层排窗。烧坏的窗户用木板封住，底层留给后面的店面。
        for(int Floor=1;Floor<Stories;++Floor) {
            const double Z=Floor*282.+141;
            Add(Trim,{0,-6,Z-125},{W+4,18,10});
            for(int Col=-1;Col<=1;++Col) {
                const double X=Col*195.;
                const bool Burned=Damaged && (Floor>1 || Col==1);
                auto* Glass=Burned?Char:Palette.Rnd.FRand()<.084f?Palette.WarmGlass:Palette.Pane;
                Add(Palette.Iron,{X,-6,Z},{126,15,189});
                Add(Glass,{X,-15,Z},{110,6,172});
                Add(Trim,{X,-19,Z-96},{146,33,10});
                Add(Trim,{X,-12,Z+96},{136,22,12});
                if(!Burned) {
                    Add(Trim,{X,-21,Z},{4,5,174});
                    for(int J:{-1,1}) Add(Trim,{X,-22,Z+J*31.},{112,5,4});
                    if(Index%4==2) for(int J:{-1,1}) Add(Teal,{X+J*78.,-12,Z},{25,21,173});
                } else {
                    Add(Palette.Timber,{X,-23,Z-18},{167,9,19},Palette.Rnd.FRandRange(-30,25));
                    Add(Palette.Timber,{X,-26,Z+35},{152,8,19},Palette.Rnd.FRandRange(-27,30));
                    Add(Char,{X,-2,Z+105},{111,7,34});
                }
            }
        }
        Add(Palette.Timber,{0,-11,134},{W-69,20,268});
        for(int J=-2;J<=2;++J) {
            const double X=J*122.;
            Add(J==0?Teal:Palette.Pane,{X,-26,131},{108,11,203});
            Add(Trim,{X,-35,166},{106,8,6});
            Add(Trim,{X,-35,138},{5,8,181});
        }
        Add(Index%2?Teal:Canopy,{0,-20,265},{W-48,62,48});
        Add(Trim,{0,-25,293},{W,71,9});
        if(Index%3!=0) {
            for(int J=-6;J<=6;++J) {
                auto* Cloth=J%2?Palette.Pale:Index%2?Teal:Canopy;
                Add(Cloth,{J*46.,-76,230},{46,102,9});
                Add(Cloth,{J*46.,-122,216},{46,8,23});
            }
        }
        if(Index%2) {
            auto* Sign=Component<UTextRenderComponent>(Scene.Owner,Scene.Root);
            static const TCHAR* const Names[]={TEXT("KADE  17"),TEXT("DE  HAVEN"),TEXT("WERF  NOORD"),TEXT("KOFFIE"),TEXT("HOTEL  MAAS"),TEXT("ZUIDKADE")};
            Sign->SetText(FText::FromString(Names[Index%6]));
            Sign->SetHorizontalAlignment(EHTA_Center); Sign->SetVerticalAlignment(EVRTA_TextCenter);
            Sign->SetWorldSize(41.f); Sign->SetRelativeLocationAndRotation(Local({0,-53,265}),FRotator(0,Azimuth-90,0));
            NoPhysics(*Sign); Sign->SetCastShadow(false); Sign->RegisterComponent();
        }
        if(Damaged) Scatter(Local({20,-124,3}),254,115);
    };
    // 先在河道两侧排房屋，再沿街区两端排房屋，给中间的河道留出缺口。
    for(int I=0;I<14;++I) {
        const double X=(I-6.5)*755.;
        House({X,4280.+Palette.Rnd.FRandRange(-75,80),0},0,I);
        House({X,-4330.+Palette.Rnd.FRandRange(-90,120),0},180,I+23);
    }
    for(int I=0;I<12;++I) {
        const double Y=(I-5.5)*753.;
        if(FMath::Abs(Y)<780) continue;
        House({5010.+Palette.Rnd.FRandRange(-80,80),Y,0},-90,I+35);
        House({-5110.+Palette.Rnd.FRandRange(-120,75),Y,0},90,I+46);
    }
    // A landmark with a slate lantern and brass clock. Visible above the eastern quay.
    const FVector Tower(1310,5480,0);
    auto* Dial=Scene.MakeBatch(TEXT("ClockFace"),Scene.CylinderMesh,Scene.MakePaint({.79f,.68f,.45f}));
    Palette.DarkBrick->AddInstance(Box(Tower+FVector(0,0,1190),{660,660,2380}));
    for(int Tier=0;Tier<5;Tier++)
        Palette.Concrete->AddInstance(Box(Tower+FVector(0,0,790.+Tier*406),{713,713,33}));
    // 绕塔身每转四分之一圈就放一个钟面，刻度和指针也跟着转向。
    for(int J=0;J<4;++J) {
        const FRotator FaceRotation(0,J*90.,0);
        const FVector C=Tower+FaceRotation.RotateVector({335,0,2180});
        Dial->AddInstance(Box(C,{301,301,16},FRotator(90,J*90.,0)));
        for(int Tick=0;Tick<12;++Tick) {
            const double A=Tick*PI/6;
            const FVector Axis=FaceRotation.RotateVector({0,FMath::Sin(A),FMath::Cos(A)});
            Girder(Palette.Iron,C+FaceRotation.Vector()*11+Axis*114,C+FaceRotation.Vector()*11+Axis*140,9);
        }
        const FVector Hub=C+FaceRotation.Vector()*16;
        Girder(Palette.Iron,Hub,Hub+FaceRotation.RotateVector({0,-65,48}),12);
        Girder(Palette.Iron,Hub,Hub+FaceRotation.RotateVector({0,40,105}),9);
        for(double Col:{-207.,0.,207.}) Palette.Iron->AddInstance(Box(Tower+FaceRotation.RotateVector({332,Col,1750}),{14,109,302},FaceRotation));
    }
    for(int I=0;I<12;I++) Palette.Roof->AddInstance(Box(Tower+FVector(0,0,2420.+I*31.),{745.-I*43.,745.-I*43.,34}));
    Bollard->AddInstance(Box(Tower+FVector(0,0,2920),{224,224,310}));
    for(int I=0;I<9;++I) Bollard->AddInstance(Box(Tower+FVector(0,0,3080.+I*48.),{276.-I*29.,276.-I*29.,56}));
    Pipes->AddInstance(Box(Tower+FVector(0,0,3520),{9,9,265}));
    for(int Side : {-1,1}) {
        // Canal-end steel truss and a riveted crane. Keep the sightline to all points clear.
        const FVector Base(Side*4580.,Side*810.,0);
        for(int I : {-1,1}) for(int J : {-1,1})
            Girder(Palette.Iron,Base+FVector(I*158.,J*149.,0),Base+FVector(I*88.,J*77.,1090),31);
        Palette.Oxide->AddInstance(Box(Base+FVector(0,0,1090),{346,281,82}));
        Palette.Zinc->AddInstance(Box(Base+FVector(0,Side*48.,1230),{223,199,215}));
        Palette.Pane->AddInstance(Box(Base+FVector(-Side*114.,Side*48.,1270),{7,158,86}));
        const FVector Boom=Base+FVector(0,0,1300),Span(-Side*350.,-Side*1840.,710),Rise(0,0,116);
        Girder(Palette.Oxide,Boom,Boom+Span,26); Girder(Palette.Oxide,Boom+Rise,Boom+Span+Rise,20);
        // 把吊臂分成小段，每段用竖梁和斜梁撑起上下两根长梁。
        for(int Bay=0;Bay<13;++Bay) {
            const FVector Start=Boom+Span*(Bay/13.), End=Boom+Span*((Bay+1)/13.);
            Girder(Palette.Oxide,Start,Start+Rise,12); Girder(Palette.Oxide,Start+Rise,End,11);
        }
        const FVector Tip=Boom+Span;
        Girder(Palette.Iron,Tip,Tip-FVector(0,0,550),5);
        Palette.Oxide->AddInstance(Box(Tip-FVector(0,0,570),{57,46,48}));
        Cable(Boom+FVector(0,Side*310.,10),Boom+Span*.73+Rise,12,6);
        Palette.Oxide->AddInstance(Box(Boom+FVector(0,Side*236.,-5),{209,415,75}));
        const FVector Deck(Side*6130.,0,313.);
        Palette.Iron->AddInstance(Box(Deck,{620,2630,72}));
        for(int I:{-1,1}) {
            const FVector Edge=Deck+FVector(I*285.,0,0);
            for(int J=-6;J<6;J++) {
                // 算出拱顶曲线上的相邻两点，连成一段拱梁，再接一根竖梁到桥面。
                auto Arch=[&](double T){return Edge+FVector(0,T*200.,93.+445.*(1.-T*T/36.));};
                Girder(Palette.Oxide,Arch(J),Arch(J+1),33);
                Girder(Palette.Oxide,Arch(J),Edge+FVector(0,J*200.,0),13);
            }
        }
    }
    UE_LOG(LogTemp, Display, TEXT("Harbor streets: %d scanned props, %d surface clusters, 48 canal houses"),Palette.NumProps,Scene.MapFootprints.Num());
}
