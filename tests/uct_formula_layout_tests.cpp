#include "okuflow/common/uct_formula_artifact.hpp"
#include <QtTest>
#include <QPainter>
#include <QFontDatabase>

class FormulaLayoutTests final:public QObject {
    Q_OBJECT
private slots:
    void initTestCase() {QVERIFY(QFontDatabase::addApplicationFont(QStringLiteral("C:/Windows/Fonts/segoeui.ttf"))>=0);}
    void fractionsAndSuperscriptsAreVectorPaths() {
        const auto layout=okuflow::uct::formula::Typeset(QStringLiteral("K = \\frac{1}{2} m v^{2}"));
        QVERIFY2(layout.path,qPrintable(layout.error));
        QVERIFY(layout.path->elementCount()>100);
        const auto b=layout.path->boundingRect();
        QVERIFY(qAbs(b.x())<0.001 && qAbs(b.y())<0.001);
        QVERIFY(qAbs(b.width()-1)<0.001 && qAbs(b.height()-1)<0.001);
        QImage image(1200,400,QImage::Format_ARGB32);image.fill(Qt::black);
        QPainter painter(&image);painter.scale(1200,400);painter.fillPath(*layout.path,Qt::yellow);painter.end();
        int pixels=0;for(int y=0;y<image.height();++y)for(int x=0;x<image.width();++x)pixels+=image.pixelColor(x,y).red()>128;
        QVERIFY(pixels>1000);
    }
    void commonMathUsesBoundedAtoms() {
        for (const auto& text : QStringList{
            "a_i^2 + b^{n+1}", "f'(x) = \\sin(x)", "\\frac{\\dfrac{a}{b}}{\\sqrt[3]{c}}",
            "\\sum_{i=1}^{n} i", "\\left(\\alpha + \\beta\\right)\\,\\pi",
            "\\sqrt{x^2+y^2}", "\\mathrm{kg}\\;\\text{per hour}", "1.25 < 2",
            "\\left(\\frac{a}{b}\\right)^2", "\\left\\{x\\right\\}", "\\left.x\\right|_0^1",
            "\\left\\langle a,b\\right\\rangle", "\\displaystyle\\lim_{x\\to 0} f''(x)",
            "\\sqrt[n]{x}", "x^\\alpha\\ne a_\\infty", "x\\neq y", "\\mathbf{x}\\in\\mathbb{R}",
            "\\tfrac{1}{2} = 50\\%", "a\\notin\\mathcal{A}", "x\\quad y",
            QString(12,'{') + "x" + QString(12,'}')}) {
            const auto layout = okuflow::uct::formula::Typeset(text);
            QVERIFY2(layout.path, qPrintable(text + " " + layout.error));
            QVERIFY(layout.size.isValid() && !layout.path->isEmpty());
        }
    }
    void repeatedRenderingDoesNotCarryState() {
        const QString text = QStringLiteral("\\frac{x_{i}^2}{\\sqrt{1+\\alpha}}");
        const auto baseline = okuflow::uct::formula::Typeset(text);
        QVERIFY(baseline.path);
        for (int i = 0; i < 100; ++i) {
            QVERIFY(!okuflow::uct::formula::Typeset("\\frac{a}{}").path);
            QVERIFY(okuflow::uct::formula::Typeset("\\left(\\sum_{i=1}^{n} i\\right)^2").path);
            const auto layout = okuflow::uct::formula::Typeset(text);
            QVERIFY(layout.path);
            QCOMPARE(layout.size,baseline.size);
            QVERIFY(*layout.path == *baseline.path);
        }
    }
    void unsafeOrUnboundedLayoutKeepsOriginal() {
        for (const auto& text : QStringList{
            "\\input{private}", "\\newcommand{\\x}{x}\\x", QString(9000,'x'), "\\begin{document}x\\end{document}",
            "\\begin{matrix}a&b\\end{matrix}", "\\begin{cases}x\\end{cases}", "\\begin{array}{c}x\\end{array}",
            "a&b", "a\\\\b", "x\\", "a%b", "$x$", "x\n", QString(QChar(0x03b1)), "x^", "x_2_3",
            "\\frac{a}", "\\frac{}{b}", "\\frac a b", "\\sqrt[]{x}", "\\sqrt[1234]{x}",
            "\\left(x", "\\right)", "\\left(\\right)", "\\text{\\alpha}", "{}", "a}", "{b", QString(513,'a'),
            "\\,", "\\left.\\right.", "x^\\frac", "\\sqrt[abc]{x}", "\\mathbb{a}", "\\text{  }",
            QString(13,'{') + "x" + QString(13,'}'), QString(2049,' ') + "x"}) {
            const auto layout = okuflow::uct::formula::Typeset(text);
            QVERIFY2(!layout.path && !layout.error.isEmpty(), qPrintable(text.left(80)));
        }
        QVERIFY(okuflow::uct::formula::Typeset("x^2").path);
    }
};
QTEST_MAIN(FormulaLayoutTests)
#include "uct_formula_layout_tests.moc"
