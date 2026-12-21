#pragma once

#include "../src/common/uct_letter_cover_image.hpp"
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
#include <QAccessibilityHints>
#include <QStyleHints>
#include <QScopeGuard>
#endif

namespace uct_cover_test {
using namespace okuflow::uct;
using surface_geometry::Rgb;

// A sloping paper colour with four separated stroke groups. Leave clean
// paper between groups so painting a bounding box cannot pass this test.
inline QImage Sample(bool inverted=false, bool flat=false, bool noisy=false)
{
    QImage image(108,42,QImage::Format_ARGB32);
    for (int y=0; y<image.height(); ++y) {
        for (int x=0; x<image.width(); ++x) {
            int v=flat ? 225 : 195+x/3+y/4;
            if (noisy && (x%2)) v-=64;
            if (y>=5 && y<37 && x>=6 && x<102 && (x-6)%24<6) v=0;
            if (inverted) v=255-v;
            image.setPixel(x,y,qRgb(v,v,v));
        }
    }
    return image;
}

// A background transition can continue beneath text when both sides
// agree. Shifting the lower edge must instead reject the reconstruction.
inline QImage PaperEdge(bool inverted, bool shifted)
{
    auto image=Sample(inverted,true);
    for (int y=0; y<image.height(); ++y) for (int x=0; x<image.width(); ++x) {
        if (image.pixelColor(x,y).red() != (inverted ? 30 : 225)) continue;
        const int shade=x<(shifted && y>=20 ? 62 : 54) ? 196 : 244;
        const int v=inverted ? 255-shade : shade;
        image.setPixel(x,y,qRgb(v,v,v));
    }
    return image;
}

inline cover::Evidence Measure(const QImage& image, bool inverted=false, int y0=5,
                              int w=96, int h=32)
{
    const cover::Pixels sample{image.constBits(),std::size_t(image.bytesPerLine()),image.width(),image.height(),
                               {6.25,y0+.25,double(w),double(h)}};
    const int f=inverted ? 255 : 0, b=inverted ? 30 : 225;
    cover::Scratch scratch;
    cover::Evidence out{};
    cover::Analyze(surface_geometry::SerialTeam{},{f,f,f},{b,b,b},sample,scratch,out);
    return out;
}

inline void Cpu()
{
    const auto footprint = cover::SampledBox({6.75,5.25,96.5,32.25});
    QCOMPARE(footprint.x,4.);
    QCOMPARE(footprint.y,3.);
    QCOMPARE(footprint.width,101.);
    QCOMPARE(footprint.height,37.);
    QVERIFY(!cover::ValidFit({NAN,0,96,32}));
    const auto paper = Sample();
    RecognizedWord uncolored;
    uncolored.boundsPx = {6.25, 5.25, 96, 32};
    QVERIFY(!MeasureLetterCover(paper, uncolored));
    uncolored.colors = LineColors{QColor(Qt::black), QColor(225,225,225)};
    QVERIFY(!MeasureLetterCover({}, uncolored));
    const auto fit = MeasureLetterCover(paper, uncolored);
    QVERIFY(fit);
    const auto sampled = Measure(paper);
    QCOMPARE(std::memcmp(fit.get(), &sampled, sizeof(sampled)), 0);
    SourceStamp stamp;
    QVERIFY(!CanMeasureCover(stamp));
    stamp.immutableSelectedInput=true;
    QVERIFY(CanMeasureCover(stamp));
    stamp.temporallySmoothed=true;
    QVERIFY(!CanMeasureCover(stamp));
    stamp.temporallySmoothed=false;
    stamp.liveCameraCapture=true;
    QVERIFY(!CanMeasureCover(stamp));

    for (bool inverted : {false,true}) {
        const auto image=Sample(inverted);
        auto evidence=Measure(image,inverted);
        QVERIFY(cover::Valid(evidence));
        int runs=0;
        for (int y=0; y<evidence.height; ++y) for (int x=0; x<evidence.width; ++x) {
            if (!evidence.Contains(x,y)) continue;
            QVERIFY(y>=1 && y<=34);
            const auto p=cover::Paper(evidence.paper,x,y,evidence.width,evidence.height);
            int expected=195+(4+x*100/96)/3+(3+y)/4;
            if (inverted) expected=255-expected;
            QVERIFY(std::abs(int(p.r)-expected)<=3);
            if (x && evidence.Contains(x-1,y)) continue;
            QVERIFY(std::abs(x-(runs%4)*24)<=3);
            ++runs;
        }
        QCOMPARE(runs,34*4);
        const auto edge=Measure(PaperEdge(inverted,false),inverted);
        QVERIFY(cover::Valid(edge));
        QCOMPARE(int(edge.paper[47].r),inverted ? 59 : 196);
        QCOMPARE(int(edge.paper[48].r),inverted ? 11 : 244);
        QVERIFY(!cover::Valid(Measure(PaperEdge(inverted,true),inverted)));
        const auto narrow=Measure(image,inverted,5,28,32);
        QVERIFY(cover::Valid(narrow));
        auto corrupt=narrow;
        corrupt.bits[0][1]=1;
        ++corrupt.count;
        QVERIFY(!cover::Valid(corrupt));
        QVERIFY(!cover::Valid(Measure(Sample(inverted,true),inverted)));
        QVERIFY(!cover::Valid(Measure(Sample(inverted,false,true),inverted)));
        QVERIFY(!cover::Valid(Measure(image,inverted,0)));
        QVERIFY(!cover::Valid(Measure(image,inverted,5,cover::Columns*3+1)));
        auto textured=image.copy();
        textured.setPixel(20,20,qRgb(230,110,250));
        QVERIFY(!cover::Valid(Measure(textured,inverted)));
        ++evidence.count;
        QVERIFY(!cover::Valid(evidence));
    }
}

inline void Paint()
{
    using Overlay=okuflow::UltraClearTextOverlay;
    QWidget owner;
    owner.resize(320,180);
    owner.show();
    Overlay overlay(&owner,&owner);
    const okuflow::ViewTransform view{0,0,1,1,0,0,1,1,true};
    overlay.SetViewTransform(view);
    auto e=std::make_shared<cover::Evidence>(Measure(Sample()));
    Overlay::SceneWord word{QStringLiteral("M"),{.2,.3,.6,.4},{Qt::black,QColor(225,225,225)},1,{},0};
    word.cover=e;
    overlay.SetWords({word});
    QTRY_VERIFY(overlay.PaintedGeometryCurrent());
    const auto render=[&]{
        QImage image(owner.size(),QImage::Format_ARGB32);
        image.fill(Qt::magenta);
        QPainter painter(&image);
        overlay.CaptureSnapshot(view,image.size()).Paint(painter,image.size());
        painter.end();
        return image;
    };
    const auto count=[](const QImage& image,auto predicate){
        int hits=0;
        for (int y=54; y<126; ++y)
            for (int x=64; x<256; ++x)
                hits+=predicate(image.pixelColor(x,y));
        return hits;
    };
    const auto original=[](QColor c){return c==QColor(Qt::magenta);};
    QVERIFY(!count(render(),original));
    overlay.SetPreserveBackground(true);
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    // Exercise the real Qt connection in the fixture process. Emitting a
    // notification neither changes the OS preference nor requires a reread.
    auto* hints = const_cast<QAccessibilityHints*>(QGuiApplication::styleHints()->accessibility());
    const auto restore = qScopeGuard([hints] { hints->contrastPreferenceChanged(hints->contrastPreference()); });
    hints->contrastPreferenceChanged(Qt::ContrastPreference::HighContrast);
    QCOMPARE(count(render(),original),0);
    hints->contrastPreferenceChanged(Qt::ContrastPreference::NoPreference);
#endif
    const auto source=render();
    QVERIFY(count(source,original)>1000); // retained native background
    QVERIFY(count(source,[](QColor c){return c.red()>=195 && c.red()<217 && c.red()==c.green();})>100);
    QVERIFY(count(source,[](QColor c){return c.red()==0 && c.green()==0;})>100); // replacement
    overlay.SetDisplayColors(Overlay::DisplayColors::Inverted);
    const auto inverse=render();
    QCOMPARE(count(inverse,original),count(source,original));
    QVERIFY(count(inverse,[](QColor c){return c.red()>=22 && c.red()<60 && c.red()==c.green();})>100);
    std::array<std::uint32_t,256> lut{};
    for (int i=0; i<256; ++i) lut[i]=qRgb(i,i,77);
    overlay.SetDisplayColors(Overlay::DisplayColors::LumaLut,lut);
    const auto mapped=render();
    QCOMPARE(count(mapped,original),count(source,original));
    QVERIFY(count(mapped,[](QColor c){return c.blue()==77 && c.red()>=195;})>100);
    // One unreadable middle bin must veto the wash even with both ends
    // safe. The solid fallback still uses the selected display palette.
    lut[212]=lut[0];
    overlay.SetDisplayColors(Overlay::DisplayColors::LumaLut,lut);
    const auto plate=render();
    QCOMPARE(count(plate,original),0);
    QVERIFY(count(plate,[](QColor c){return c==QColor(225,225,77);})>100);
    overlay.SetDisplayColors(Overlay::DisplayColors::Inverted);
    QCOMPARE(count(render(),original),count(source,original));
    overlay.SetDisplayColors(Overlay::DisplayColors::Source);
    overlay.SetPreserveBackground(false);
    QCOMPARE(count(render(),original),0);
    overlay.SetPreserveBackground(true);
    word.cover.reset();
    overlay.SetWords({word});
    QTRY_VERIFY(overlay.PaintedGeometryCurrent());
    QCOMPARE(count(render(),original),0); // ordinary fallback
    auto lowContrast=std::make_shared<cover::Evidence>(*e);
    lowContrast->paper[0]={80,80,80};
    word.cover=lowContrast;
    overlay.SetWords({word});
    QTRY_VERIFY(overlay.PaintedGeometryCurrent());
    QCOMPARE(count(render(),original),0);
    // A gray just bright enough for black can become too light for
    // white after inversion. Test the final colors in both modes.
    auto midTone=std::make_shared<cover::Evidence>(*e);
    for (auto& p : midTone->paper) p={154,154,154};
    midTone->residual=0;
    word.cover=midTone;
    overlay.SetWords({word});
    QTRY_VERIFY(overlay.PaintedGeometryCurrent());
    QCOMPARE(count(render(),original),count(source,original));
    overlay.SetDisplayColors(Overlay::DisplayColors::Inverted);
    QCOMPARE(count(render(),original),0);
    overlay.SetDisplayColors(Overlay::DisplayColors::Source);
    word.cover=e;
    // The measured mask may use its fringe until a neighbouring word
    // touches that fringe. A subsequent palette change must keep the clip.
    QVERIFY(!original(source.pixelColor(63,90)));
    auto neighbour=word;
    neighbour.wordIndex=1;
    neighbour.sceneRect={.802,.3,.13,.4};
    neighbour.cover.reset();
    overlay.SetWords({word,neighbour});
    QTRY_VERIFY(overlay.PaintedGeometryCurrent());
    const auto cropped=render();
    QVERIFY(original(cropped.pixelColor(63,90)));
    QVERIFY(count(cropped,original)>1000);
    overlay.SetDisplayColors(Overlay::DisplayColors::Inverted);
    QVERIFY(original(render().pixelColor(63,90)));
    overlay.SetDisplayColors(Overlay::DisplayColors::Source);
    // The common baseline now places the replacement outside measured
    // paper. A full plate must protect the entire moved glyph.
    neighbour.sceneRect={.84,.38,.13,.4};
    overlay.SetWords({word,neighbour});
    QTRY_VERIFY(overlay.PaintedGeometryCurrent());
    QCOMPARE(count(render(),original),0);
    word.protectedSceneRects={word.sceneRect};
    overlay.SetWords({word});
    QTRY_VERIFY(overlay.PaintedGeometryCurrent());
    QCOMPARE(count(render(),original),192*72);
}

#if OKUFLOW_ENABLE_CUDA
inline void Gpu()
{
    using namespace uct_geometry_test;
    FixtureStream stream;
    GpuBuffer<gpu::SurfaceRequest> requests(1);
    GpuBuffer<gpu::Colors> colors(1);
    GpuBuffer<gpu::Fit> fits(1);
    GpuBuffer<gpu::OrientedFit> oriented(1);
    GpuBuffer<gpu::SurfaceFit> result(1);
    GpuBuffer<cover::Evidence> covers(1);
    for (bool inverse : {false,true}) for (int mode : {0,1,2,3,4,5,6,7}) {
        auto image=(mode==5 || mode==6) ? PaperEdge(inverse,mode==6) : Sample(inverse,mode==1,mode==2);
        if (mode==4) image.setPixel(20,20,qRgb(230,110,250));
        const int f=inverse?255:0,b=inverse?30:225;
        const gpu::Colors color{{f,f,f},{b,b,b}};
        const gpu::SurfaceRequest request{{5,4,1,0,0,1,98,34,0,0},0,0,0};
        const gpu::Fit fit=mode==3 ? gpu::Fit{5,4,98,34} : gpu::Fit{6.25,5.25,mode==7 ? 28. : 96.,32};
        GpuBuffer<unsigned char> pixels(image.sizeInBytes());
        QCOMPARE(cudaMemcpyAsync(pixels.data,image.constBits(),image.sizeInBytes(),cudaMemcpyHostToDevice,stream.value),cudaSuccess);
        QCOMPARE(cudaMemcpyAsync(requests.data,&request,sizeof(request),cudaMemcpyHostToDevice,stream.value),cudaSuccess);
        QCOMPARE(cudaMemcpyAsync(colors.data,&color,sizeof(color),cudaMemcpyHostToDevice,stream.value),cudaSuccess);
        QCOMPARE(cudaMemcpyAsync(fits.data,&fit,sizeof(fit),cudaMemcpyHostToDevice,stream.value),cudaSuccess);
        QCOMPARE(cudaMemsetAsync(covers.data,0xaa,sizeof(cover::Evidence),stream.value),cudaSuccess);
        gpu::SurfaceFrames(pixels.data,image.bytesPerLine(),image.width(),image.height(),requests.data,1,
                           colors.data,fits.data,oriented.data,result.data,stream.value,covers.data);
        QCOMPARE(cudaGetLastError(),cudaSuccess);
        cover::Evidence actual;
        QCOMPARE(cudaMemcpyAsync(&actual,covers.data,sizeof(actual),cudaMemcpyDeviceToHost,stream.value),cudaSuccess);
        QCOMPARE(cudaStreamSynchronize(stream.value),cudaSuccess);
        const auto expected=mode==3 ? cover::Evidence{} : Measure(image,inverse,5,int(fit.w));
        QCOMPARE(actual.count,expected.count);
        QCOMPARE(std::memcmp(&actual,&expected,sizeof(actual)),0);
    }
}
#endif
} // namespace uct_cover_test
