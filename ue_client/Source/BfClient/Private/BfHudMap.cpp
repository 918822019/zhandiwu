#include "BfHudMap.h"
#include "BfContentCatalog.h"
#include "BfRenderDirectorActor.h"

namespace BfHud
{
// 地图和相机都采用 UE 的厘米坐标。X 增大表示向北，Y 增大表示向东。
// 地图只读本机已有的数据。下面的 Until 是图标显示期限，不改变核心中的角色状态。
// 为每个敌方槽位保存允许显示到什么时刻。游戏内的开火事件会刷新对应槽位的期限；本机存活时，还会刷新与它相距不超过 12 米的存活敌方角色。
void UpdateEnemyReveals(const BfFrame& F, int32 Local, double Now, double (&Until)[SIM_MAX_PLAYERS])
{
    for (uint32 I=0; I<F.fx_count; ++I)
    {
        const SimFxEvent& Event=F.fx[I];
        if (Event.fx_type==SIM_FX_MUZZLE_FLASH && Event.shooter_slot<SIM_MAX_PLAYERS &&
            Event.shooter_slot%2!=Local%2)
            Until[Event.shooter_slot]=Now+2.5;
    }

    const auto& Me=F.soldiers[Local];
    if (!Me.scale[0] || !F.health[Local]) return;
    for (int32 I=1-Local%2; I<SIM_MAX_PLAYERS; I+=2)
    {
        const auto& Other=F.soldiers[I];
        if (!Other.scale[0] || !F.health[I]) continue;
        const float Dx=Other.position[0]-Me.position[0];
        const float Dy=Other.position[1]-Me.position[1];
        const float Dz=Other.position[2]-Me.position[2];
        if (Dx*Dx+Dy*Dy+Dz*Dz<=1200.f*1200.f) Until[I]=Now+2.5;
    }
}

// 把 UE 世界坐标（厘米）映射到 HUD 逻辑坐标。Focus 是镜头关注的地图中心，Scale 是每厘米的显示长度，SinYaw、CosYaw 控制地图旋转。
struct FBfMapView
{
    float X,Y,Size;
    FVector2D Focus;
    double Scale;
    float SinYaw,CosYaw;

    // 先减去中心，再把东、北两个水平方向乘旋转矩阵。最后加屏幕中心，并翻转纵向，使地图正北在未旋转时指向屏幕上方。
    FVector2D Project(double WorldX, double WorldY) const
    {
        const double North=WorldX-Focus.X, East=WorldY-Focus.Y;
        return {X+Size*.5+(East*CosYaw-North*SinYaw)*Scale,
                Y+Size*.5-(North*CosYaw+East*SinYaw)*Scale};
    }

    // 给点状标记预留完整半径。若点的位置距离任一边缘太近，调用者可跳过整枚标记，不会只露出半个字或图标。
    bool Contains(FVector2D P, double Margin) const
    {
        return P.X>=X+Margin && P.X<=X+Size-Margin &&
               P.Y>=Y+Margin && P.Y<=Y+Size-Margin;
    }

    // 矩形有四个顶点，每裁掉一侧最多多出一个顶点，所以每组临时数组留八个位置。
    // 河岸或建筑轮廓经过旋转可能横跨边界。把四个角投影到屏幕后依次裁剪左、右、上、下四边，避免多边形画到小地图外。
    void Paint(const FOverlay& D,const FBox2D& Box,FLinearColor Tint) const
    {
        // 地图朝北且没有旋转时，投影仍是水平矩形，只需把四条边限制在绘图区域内。旋转地图后才需要下面逐边裁剪多边形的过程。
        if (SinYaw==0.f && CosYaw==1.f)
        {
            const FVector2D A=Project(Box.Max.X,Box.Min.Y),B=Project(Box.Min.X,Box.Max.Y);
            const double Left=FMath::Max(A.X,double(X)),Top=FMath::Max(A.Y,double(Y));
            const double Right=FMath::Min(B.X,double(X+Size)),Bottom=FMath::Min(B.Y,double(Y+Size));
            D.Box(Left,Top,Right-Left,Bottom-Top,Tint);
            return;
        }
        FVector2D Vertices[2][8];
        Vertices[0][0]=Project(Box.Min.X,Box.Min.Y);
        Vertices[0][1]=Project(Box.Max.X,Box.Min.Y);
        Vertices[0][2]=Project(Box.Max.X,Box.Max.Y);
        Vertices[0][3]=Project(Box.Min.X,Box.Max.Y);
        int32 Count=4;
        const double Edges[]={X,X+Size,Y,Y+Size};
        for (int32 Edge=0; Edge<4 && Count; ++Edge)
        {
            // 每裁一条边就互换输入和输出数组。四边处理完又回到第一个数组；剩余凸多边形可以用第一个顶点为扇心逐个画成三角形。
            const FVector2D* Source=Vertices[Edge%2];
            FVector2D* Dest=Vertices[(Edge+1)%2];
            int32 Written=0;
            FVector2D Prev=Source[Count-1];
            auto Distance=[&](FVector2D P) {
                const double Axis=Edge<2 ? P.X : P.Y;
                return (Edge%2 ? -1. : 1.)*(Axis-Edges[Edge]);
            };
            double A=Distance(Prev);
            for (int32 I=0; I<Count; ++I)
            {
                const FVector2D P=Source[I];
                const double B=Distance(P);
                // A、B 是相邻顶点到当前裁剪边界的有符号距离。符号相反说明线段跨过边界，按距离比例求交点，再保留内侧顶点。
                if ((A<0 && B>0) || (A>0 && B<0))
                    Dest[Written++]=Prev+(P-Prev)*(A/(A-B));
                if (B>=0) Dest[Written++]=P;
                A=B;
                Prev=P;
            }
            Count=Written;
        }
        for (int32 I=2; I<Count; ++I)
            D.Triangle(Vertices[0][0],Vertices[0][I-1],Vertices[0][I],Tint);
    }
};

// 大小地图共用同一套投影和图层。先画地面，再叠掩体、未完全损毁的建筑、人物与旗点，最后画方向与比例尺。
void DrawBattlefieldMap(const FOverlay& D,const ABfRenderDirectorActor& Director,const BfFrame& F,
                      int32 Local,float Yaw,float X,float Y,float Size,float Zoom,bool bRotate,
                      bool bOverview,const double (&EnemyRevealUntil)[SIM_MAX_PLAYERS],double Now, const FOrderMarker& Order)
{
    FBox2D Bounds(ForceInit);
    for (const FBox2D& Bank : Director.GetBankBounds()) { Bounds+=Bank.Min; Bounds+=Bank.Max; }
    if (!Bounds.bIsValid) return;
    const FVector2D Extent=Bounds.GetSize();
    const double Span=FMath::Max(Extent.X,Extent.Y);
    if (Span<=0.) return;
    const auto& Me=F.soldiers[Local];
    // 放大或旋转时地图跟随玩家。其余时候取整块场地的中心，按较长边计算比例。
    const FVector2D Focus=(bRotate || Zoom>1.f) && Me.scale[0]
        ? FVector2D(Me.position[0],Me.position[1]) : Bounds.GetCenter();
    FBfMapView Map{X,Y,Size,Focus,(Size-6.)*Zoom/Span,0.f,1.f};
    if (bRotate) FMath::SinCos(&Map.SinYaw,&Map.CosYaw,FMath::DegreesToRadians(Yaw));

    const float Alpha=bOverview ? .89f : .80f;
    const FLinearColor Bank(.076f,.107f,.117f,Alpha), Shore(.26f,.35f,.36f,Alpha);
    const FLinearColor Block(.45f,.54f,.54f,Alpha);
    // 只有港区才画水面和沿岸亮线。靶场的地面直接连成一片。
    const bool bHarbor=Director.GetCurrentThemeId()==TEXT("rotterdam_harbor");
    D.Box(X,Y,Size,Size,bHarbor ? FLinearColor(.013f,.071f,.122f,.95f) : GlassDark);
    for (const FBox2D& B : Director.GetBankBounds())
    {
        Map.Paint(D,B,Bank);
        if (!bHarbor) continue;
        FBox2D Edge=B;
        if (B.GetCenter().Y<Bounds.GetCenter().Y) Edge.Min.Y=FMath::Max(B.Min.Y,B.Max.Y-1.5/Map.Scale);
        else Edge.Max.Y=FMath::Min(B.Max.Y,B.Min.Y+1.5/Map.Scale);
        Map.Paint(D,Edge,Shore);
    }
    // 每隔 1000 厘米画一条线，构成 10 米方格。网格与岸边使用同一套投影和裁剪，
    // 玩家转身或缩放时，两者仍能对齐，线也不会越出地图边缘。
    const double HalfWidth=.5/(Map.Scale*D.S);
    const double HalfSpan=.72*Size/Map.Scale;
    const FLinearColor ChartLine=Opacity(White,bOverview?.105f:.085f);
    for(int32 Axis=0;Axis<2;++Axis)
    {
        const double Center=Axis ? Focus.Y : Focus.X;
        const int32 Begin=FMath::CeilToInt((Center-HalfSpan)/1000.);
        const int32 End=FMath::FloorToInt((Center+HalfSpan)/1000.);
        for(int32 I=Begin; I<=End; ++I)
        {
            const FVector2D Mid=Axis ? FVector2D(Focus.X,I*1000.) : FVector2D(I*1000.,Focus.Y);
            const FVector2D Radius=Axis ? FVector2D(HalfSpan,HalfWidth) : FVector2D(HalfWidth,HalfSpan);
            Map.Paint(D,FBox2D(Mid-Radius,Mid+Radius),ChartLine);
        }
    }
    for (const FBox2D& B : Director.GetBridgeBounds())
    {
        Map.Paint(D,B,Shore);
        const FVector2D Inset(.85/Map.Scale,.85/Map.Scale);
        if(B.GetSize().GetMin()>2.*Inset.X) Map.Paint(D,FBox2D(B.Min+Inset,B.Max-Inset),Bank);
    }
    const auto& Solids=Director.GetMapFootprints();
    for (int32 I=0; I<Solids.Num(); ++I)
    {
        // 前面的轮廓属于固定掩体。减去其数量后才得到建筑号，建筑所有存活位清零意味着整栋消失，可以跳过它的占地轮廓。
        const int32 Building=I-Director.GetCoverFootprintCount();
        if (Building>=0 && Building<int32(F.building_count) && !F.alive_masks[Building]) continue;
        const auto& Footprint=Solids[I];
        const FVector2D Rim(1.1/Map.Scale,1.1/Map.Scale);
        Map.Paint(D,FBox2D(Footprint.Min-Rim,Footprint.Max+Rim),Opacity(Ink,.76f));
        Map.Paint(D,Footprint,Building<0 ? Shore : Block);
    }
    const bool ShowPlayer=Me.scale[0] && F.health[Local];
    FVector2D Player=Map.Project(Me.position[0],Me.position[1]);
    Player.X=FMath::Clamp(Player.X,double(X+15),double(X+Size-15));
    Player.Y=FMath::Clamp(Player.Y,double(Y+15),double(Y+Size-15));
    float Sine,Cosine;
    FMath::SinCos(&Sine,&Cosine,FMath::DegreesToRadians(bRotate ? 0.f : Yaw));
    const FVector2D Ahead(Sine,-Cosine),Right(Cosine,Sine);
    if (ShowPlayer)
    {
        // 视野扇形遇到地图边缘就截短，随后再画角色图标，保证图标位于扇形上方。
        const FVector2D Tip=Player+Ahead*12.;
        const double Radius=Size*.30;
        const auto Rim=[&](float Degrees)
        {
            float SinAngle,CosAngle;
            FMath::SinCos(&SinAngle,&CosAngle,FMath::DegreesToRadians(Degrees));
            const FVector2D Ray=Ahead*CosAngle+Right*SinAngle;
            double Length=Radius;
            if (Ray.X>0.) Length=FMath::Min(Length,(X+Size-Tip.X)/Ray.X);
            if (Ray.X<0.) Length=FMath::Min(Length,(X-Tip.X)/Ray.X);
            if (Ray.Y>0.) Length=FMath::Min(Length,(Y+Size-Tip.Y)/Ray.Y);
            if (Ray.Y<0.) Length=FMath::Min(Length,(Y-Tip.Y)/Ray.Y);
            return Tip+Ray*Length;
        };
        FVector2D Previous=Rim(-30.f);
        const FLinearColor Inner=Opacity(White,.26f),Outer=Opacity(White,0.f);
        for (int32 Angle=-25; Angle<=30; Angle+=5)
        {
            const FVector2D Next=Rim(float(Angle));
            D.ShadedTriangle(Tip,Previous,Next,Inner,Outer,Outer);
            Previous=Next;
        }
    }
    for (int32 I=0; I<SIM_MAX_PLAYERS; ++I)
    {
        const auto& Other=F.soldiers[I];
        if (I==Local || !Other.scale[0] || !F.health[I]) continue;
        const bool Friendly=I%2==Local%2;
        // 队友可直接标记，而敌人只有在显示期限内才画出。与自己槽号同奇偶且每八个槽分组相同的是本小队，用独立颜色和较大标记区分。
        if (!Friendly && Now>=EnemyRevealUntil[I]) continue;
        const FVector2D P=Map.Project(Other.position[0],Other.position[1]);
        const bool SameSquad=Friendly && I/8==Local/8;
        const float R=(SameSquad ? 3.9f : 3.f)*(bOverview ? 1.35f : 1.f);
        if (!Map.Contains(P,R+2)) continue;
        if (Friendly)
        {
            const auto& Q=Other.rotation;
            const float Facing=FQuat(Q[0],Q[1],Q[2],Q[3]).Rotator().Yaw - (bRotate ? Yaw : 0.f);
            float DirSin,DirCos;
            FMath::SinCos(&DirSin,&DirCos,FMath::DegreesToRadians(Facing));
            const FVector2D Front(DirSin,-DirCos),Side(DirCos,DirSin);
            const auto Direction=[&](float Radius,FLinearColor Tint) {
                D.Triangle(P+Front*Radius,P-(Front*.75+Side*.71)*Radius,P-(Front*.75-Side*.71)*Radius,Tint);
            };
            Direction(R+1.5f,Ink);
            Direction(R,SameSquad ? Squad : IceBlue);
        }
        else
        {
            D.Box(P.X-R-.65,P.Y-R-.65,2*R+1.3,2*R+1.3,Ink);
            D.Box(P.X-R,P.Y-R,2*R,2*R,Crimson);
        }
    }
    for (int32 I=0; I<FMath::Min<int32>(F.hud.flag_count,SIM_MAX_FLAGS); ++I)
    {
        const SimFlagHud& Flag=F.hud.flags[I];
        // 旗点中心仍是模拟坐标的米制值。先用 Z、X 分量对应 UE 的 X、Y，再乘 100 变成厘米；上面读到的士兵坐标已经完成了转换。
        FVector2D P=Map.Project(100.*Flag.center[2],100.*Flag.center[0]);
        const float Radius=bOverview ? 15.f : 10.3f;
        if (I == Order.Flag)
        {
            // 小地图放大、旋转后据点可能在图外。沿中心到据点的射线缩短距离，让整枚外框停在边内。
            // 再补一个朝外的小箭头，免得把边缘提示当作据点的实际位置。
            const double Margin = Radius + 13.;
            if (!Map.Contains(P, Margin))
            {
                const FVector2D Center(X + Size * .5, Y + Size * .5);
                const FVector2D Delta = P - Center;
                const double ExtentToEdge = FMath::Max(FMath::Abs(Delta.X), FMath::Abs(Delta.Y));
                P = Center + Delta * ((Size * .5 - Margin) / ExtentToEdge);
                const FVector2D Dir = Delta.GetSafeNormal();
                const FVector2D Side(-Dir.Y, Dir.X);
                const FVector2D Base = P + Dir * (Radius + 7.);
                D.Triangle(Base + Dir * 5., Base + Side * 3., Base - Side * 3., Squad);
            }
            Order.Draw(D, P, Radius);
        }
        else if (!Map.Contains(P,Radius+1)) continue;
        const auto Color=Flag.occupants[0] && Flag.occupants[1] ? Amber : Flag.owner>1 ? White : Team(Flag.owner);
        D.Diamond(P.X,P.Y,Radius,Color);
        D.Text(FlagName(I),P.X,P.Y-(bOverview?10.f:7.5f),bOverview?18.f:13.f,White,0,TEXT("Condensed"));
    }
    if (ShowPlayer)
    {
        auto Arrow=[&](double R,FLinearColor Color) {
            const auto Tip=Player+Ahead*R,Tail=Player-Ahead*(.56*R),Notch=Player-Ahead*(.24*R);
            D.Triangle(Tip,Tail+Right*(.58*R),Notch,Color);
            D.Triangle(Tip,Notch,Tail-Right*(.58*R),Color);
        };
        Arrow(15,Ink); Arrow(12,White);
    }

    for (int32 Edge=0; Edge<2; ++Edge)
    {
        D.Box(X,Y+Edge*(Size-1),Size,1,FrostBorder);
        D.Box(X+Edge*(Size-1),Y,1,Size,FrostBorder);
        for (int32 End=0; End<2; ++End)
        {
            D.Box(X+End*(Size-11),Y+Edge*(Size-1),11,1,Opacity(White,.72f));
            D.Box(X+End*(Size-1),Y+Edge*(Size-11),1,11,Opacity(White,.72f));
        }
    }
    const FVector2D Compass(X+13,Y+14),North(-Map.SinYaw,-Map.CosYaw),East(Map.CosYaw,-Map.SinYaw);
    const FLinearColor Label=Opacity(White,.86f);
    D.Triangle(Compass+North*7.,Compass-North*3.+East*3.,Compass-North*3.-East*3.,Label);
    D.Text(BfLanguage::Text(TEXT("北"),TEXT("N")),X+29,Y+6,14,Label,0,TEXT("Medium"));
    // 10 米与这里的 1000 厘米等长，乘当前投影 Scale 可使比例尺与地图同时缩放。
    const double Bar=1000.*Map.Scale;
    D.Line(X+Size-9-Bar,Y+Size-6,X+Size-9,Y+Size-6,Label,1.f);
    D.Line(X+Size-9-Bar,Y+Size-6,X+Size-9-Bar,Y+Size-10,Label);
    D.Line(X+Size-9,Y+Size-6,X+Size-9,Y+Size-10,Label);
    D.Text(BfLanguage::Text(TEXT("10米"),TEXT("10m")),X+Size-9-FMath::Max(Bar*.5,11.),Y+Size-23,12,Label,0,TEXT("Medium"));
    if (!bOverview)
    {
        D.Text(HudFormat(TEXT("[N] %.1f 倍"),TEXT("[N] %.1fx"),Zoom),X+8,Y+Size-21,12,Label,-1,TEXT("Medium"));
        const int32 Heading = FMath::RoundToInt(FRotator::ClampAxis(Yaw)) % 360;
        D.Box(X+Size-48,Y+5,43,17,Opacity(Ink,.78f));
        D.Text(FHudLabel(TEXT("%03d°"),Heading),X+Size-26,Y+6,13,White,0,TEXT("Condensed"));
    }
}

// 小地图支持三个缩放档位，并可以随玩家旋转。生命条的颜色、长度和数字都取自当前槽。
void DrawMapAndHealth(const FOverlay& D,const ABfRenderDirectorActor& Director,const BfFrame& F,
                      int32 Local,float Yaw,bool bDamage,bool bRotate,int32 ZoomIndex,
                      const double (&EnemyRevealUntil)[SIM_MAX_PLAYERS],double Now, const FOrderMarker& Order)
{
    constexpr float X = SideMargin, Size = MinimapSize, Zoom[] = {1.f, 1.5f, 2.2f};
    // 小地图下方再给生命条留出 30 个单位，地图和生命条之间留 5 个单位。
    const float Y = D.H - BottomMargin - 30.f - 5.f - Size;
    DrawBattlefieldMap(D,Director,F,Local,Yaw,X,Y,Size,Zoom[FMath::Clamp(ZoomIndex,0,2)],bRotate,false,EnemyRevealUntil,Now,Order);
    const float HealthY=Y+Size+5;
    const uint32 Hp=F.health[Local];
    const float Pulse=.83f+.17f*float(FMath::Sin(Now*5.));
    const FLinearColor Vital=Hp<=30 ? Opacity(Crimson,Pulse) : Hp<=50 ? Amber : IceBlue;
    const FLinearColor Start=Hp<=50 ? FMath::Lerp(Vital,White,.22f) : White;
    D.GlassPanel(X,HealthY,Size,30,Vital,EAccentEdge::None);
    const FLinearColor Cross=bDamage ? Crimson : Vital;
    D.Box(X+9,HealthY+13,13,4,Cross);
    D.Box(X+13.5f,HealthY+8.5f,4,13,Cross);
    D.Text(FHudLabel(TEXT("%u"),Hp),X+32,HealthY+1,25,Start,-1,TEXT("Condensed"));
    const float TrackWidth=Size-86;
    DrawHealthBar(D,X+75,HealthY+15,TrackWidth,FrostBorder,FrostBorder);
    DrawHealthBar(D,X+75,HealthY+15,TrackWidth*FMath::Min(1.f,Hp/100.f),Start,Vital);
    for(int32 I=1;I<4;++I) D.Box(X+75+I*TrackWidth*.25f,HealthY+12,1,6,Ink);
}

// 大地图复用上面的绘制函数，参数固定为一倍缩放、朝北、总览样式。敌方标记使用和小地图同一份显示期限。
void DrawFullMap(const FOverlay& D,const ABfRenderDirectorActor& Director,const BfFrame& F,
                 int32 Local,float Yaw,const double (&EnemyRevealUntil)[SIM_MAX_PLAYERS],double Now, const FOrderMarker& Order)
{
    const float Top=D.ConquestBottom()+42.f;
    const float Size=FMath::Min(D.W*.83f,D.H-Top-50.f),X=(D.W-Size)*.5f,Y=Top;
    D.GlassPanel(X-1,Y-30,Size+2,29,IceBlue,EAccentEdge::Left);
    const auto& Entry=BfContentCatalog::MapOrDefault(Director.GetCurrentMapId());
    D.Text(HudFormat(TEXT("%s  /  战术地图"),TEXT("%s  /  TACTICAL MAP"),Entry.Name()),X+7,Y-25,18,White,-1,TEXT("Medium"),Size-110);
    D.Text(BfLanguage::Text(TEXT("[M] 关闭"),TEXT("[M] CLOSE")),X+Size-7,Y-23,15,Dim,1);
    DrawBattlefieldMap(D,Director,F,Local,Yaw,X,Y,Size,1.f,false,true,EnemyRevealUntil,Now,Order);
    const float Foot=Y+Size+2;
    D.Box(X,Foot,Size,27,GlassDark);
    const FHudPhrase Keys[] = {{TEXT("你"),TEXT("YOU")},{TEXT("小队"),TEXT("SQUAD")},{TEXT("友军"),TEXT("ALLY")},{TEXT("敌军"),TEXT("ENEMY")}};
    const FLinearColor Colors[] = {White,Squad,IceBlue,Crimson};
    for(int32 I=0;I<4;++I)
    {
        const float Marker=X+(I+.14f)*Size*.25f;
        if(I==3) D.Box(Marker,Foot+10,7,7,Colors[I]);
        else D.Triangle({Marker,Foot+17},{Marker+4,Foot+9},{Marker+8,Foot+17},Colors[I]);
        D.Text(Keys[I].Get(),Marker+15,Foot+6,13,Colors[I],-1,TEXT("Medium"),Size*.25f-28);
    }
}
} // namespace BfHud
