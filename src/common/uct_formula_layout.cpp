#include "okuflow/common/uct_formula_artifact.hpp"
#include <QGuiApplication>
#include <QPainterPathStroker>
#include <QSet>
#include <cmath>
#include <mutex>
#include <stdexcept>
#include "latex.h"
#include "atom/atom_impl.h"
#include "platform/qt/graphic_qt.h"

// Resource initialization must be in the global namespace.
static void InitializeMathResources() { Q_INIT_RESOURCE(okuflow_math_fonts); }

namespace okuflow::uct::formula {
namespace {
// The recognizer supplies untrusted text. Construct only the layout atoms we
// need. No source string, group or command is interpreted by the TeX parser.
class FormulaReader final {
    using Atom = std::shared_ptr<tex::Atom>;
    QStringView input_;
    int remaining_ = 512;
    static constexpr int maxDepth = 12;

    static void Require(bool valid) {
        if (!valid) throw std::runtime_error("Unsupported or oversized formula layout.");
    }
    QChar Peek() const { return input_.empty() ? QChar{} : input_.front(); }
    QChar Take() {
        Require(!input_.empty());
        auto c = input_.front();
        input_.slice(1);
        return c;
    }
    void Spaces() { while (Peek() == ' ') Take(); }
    QString Name() {
        const auto start = input_;
        while (Peek().isLetter()) Take();
        const auto name = start.first(start.size() - input_.size()).toString();
        Spaces();
        return name;
    }
    static Atom Letter(QChar c) {
        return std::make_shared<tex::CharAtom>(c.unicode(), "", true);
    }
    static Atom Word(QStringView word) {
        auto row = std::make_shared<tex::RowAtom>();
        for (auto c : word) {
            if (c == ' ') row->add(std::make_shared<tex::SpaceAtom>());
            else row->add(Letter(c));
        }
        return std::make_shared<tex::RomanAtom>(row);
    }
    static Atom Literal(QChar c) {
        if (c.isLetterOrNumber()) return Letter(c);
        Require(QStringView(u"+-=*/.,;:!<>()[]|").contains(c));
        return tex::SymbolAtom::get(tex::Formula::_symbolMappings.at(c.unicode()));
    }
    Atom Group(int depth) {
        Spaces();
        Require(Take() == '{');
        auto node = Sequence(depth + 1);
        Require(Take() == '}');
        return node;
    }
    Atom Script(int depth) {
        Spaces();
        if (Peek() == '{') return Group(depth);
        if (Peek() == '\\') { Take(); return Symbol(Name()); }
        Require(Peek().isLetterOrNumber());
        return Letter(Take());
    }
    std::shared_ptr<tex::SymbolAtom> Delimiter() {
        Spaces();
        auto c = Take();
        if (c == '.') return {};
        if (c == '\\') {
            if (Peek().isLetter()) {
                const auto name = Name();
                Require(name == "langle" || name == "rangle" || name == "vert" || name == "Vert");
                return tex::SymbolAtom::get(name.toStdString());
            }
            c = Take();
            if (c == '|') return tex::SymbolAtom::get("Vert");
            Require(c == '{' || c == '}');
        } else Require(QStringView(u"()[]|").contains(c));
        return tex::SymbolAtom::get(tex::Formula::_symbolMappings.at(c.unicode()));
    }
    Atom Command(int depth) {
        Require(!input_.empty());
        if (!Peek().isLetter()) {
            const auto c = Take();
            if (c == '{' || c == '}') return tex::SymbolAtom::get(c == '{' ? "lbrace" : "rbrace");
            if (c == '|') return tex::SymbolAtom::get("Vert");
            if (c == '%') return tex::SymbolAtom::get("textpercent");
            Require(QStringView(u",;:! ").contains(c));
            return std::make_shared<tex::SpaceAtom>(tex::UnitType::mu, c == '!' ? -3.f : 3.f, 0, 0);
        }
        const auto name = Name();
        if (name == "frac" || name == "dfrac" || name == "tfrac") {
            auto numerator = Group(depth);
            auto denominator = Group(depth);
            auto fraction = std::make_shared<tex::FractionAtom>(numerator, denominator);
            if (name == "frac") return fraction;
            return std::make_shared<tex::StyleAtom>(
                name == "dfrac" ? tex::TexStyle::display : tex::TexStyle::text, fraction);
        }
        if (name == "sqrt") {
            Atom index;
            if (Peek() == '[') {
                Take();
                if (Peek().isLetter()) index = Letter(Take());
                else {
                    const auto digits = input_;
                    while (Peek().isDigit()) Take();
                    const auto count = digits.size() - input_.size();
                    Require(count > 0 && count <= 3);
                    index = Word(digits.first(count));
                }
                Require(Take() == ']');
            }
            return std::make_shared<tex::NthRoot>(Group(depth), index);
        }
        if (name == "left") {
            auto left = Delimiter();
            auto body = Sequence(depth + 1, true);
            auto right = Delimiter();
            return std::make_shared<tex::FencedAtom>(body, left, right);
        }
        if (name == "mathbf") return std::make_shared<tex::BoldAtom>(Group(depth));
        if (name == "mathbb" || name == "mathcal") {
            Require(Take() == '{');
            const auto c = Take();
            Require(c.isUpper() && Take() == '}');
            return std::make_shared<tex::CharAtom>(c.unicode(), name.toStdString(), true);
        }
        if (name == "text" || name == "operatorname" || name == "mathrm" || name == "textrm") {
            Require(Take() == '{');
            const auto word = input_;
            while (Peek().isLetterOrNumber() || Peek() == ' ') Take();
            const auto letters = word.first(word.size() - input_.size());
            Require(!letters.trimmed().isEmpty() && letters.size() <= 64 && Take() == '}');
            remaining_ -= int(letters.size());
            Require(remaining_ >= 0);
            return Word(letters);
        }
        static const QSet<QString> functions = {
            "sin","cos","tan","cot","sec","csc","arcsin","arccos","arctan","sinh","cosh","tanh",
            "log","ln","exp","lim","max","min","sup","inf","det","gcd"
        };
        if (functions.contains(name)) return Word(name);
        if (name == "quad" || name == "qquad")
            return std::make_shared<tex::SpaceAtom>(tex::UnitType::mu, name == "quad" ? 18 : 36, 0, 0);
        return Symbol(name);
    }
    static Atom Symbol(const QString& name) {
        if (name == "ne" || name == "neq" || name == "notin") {
            auto row = std::make_shared<tex::RowAtom>();
            row->add(tex::SymbolAtom::get("not"));
            row->add(tex::SymbolAtom::get(name == "notin" ? "in" : "equals"));
            return row;
        }
        static const QSet<QString> symbols = {
            "cdot","times","div","pm","mp","sum","prod","int","oint","infty","partial","nabla",
            "approx","equiv","hbar","le","ge","leq","geq","alpha","beta","gamma","delta",
            "epsilon","varepsilon","zeta","eta","theta","vartheta","iota","kappa","lambda","mu",
            "nu","xi","pi","varpi","rho","varrho","sigma","varsigma","tau","upsilon","phi","varphi",
            "chi","psi","omega","Gamma","Delta","Theta","Lambda","Xi","Pi","Sigma","Upsilon","Phi",
            "Psi","Omega","in","ni","subset","supset","subseteq","supseteq","cup","cap","emptyset",
            "forall","exists","rightarrow","leftarrow","leftrightarrow","Rightarrow","Leftarrow",
            "Leftrightarrow","langle","rangle","vert","Vert","ell","imath","jmath","Re","Im",
            "perp","parallel","propto","circ"
        };
        if (name == "to") return tex::SymbolAtom::get("rightarrow");
        Require(symbols.contains(name));
        return tex::SymbolAtom::get(name.toStdString());
    }
    Atom Sequence(int depth, bool fenced = false) {
        Require(depth <= maxDepth);
        auto row = std::make_shared<tex::RowAtom>();
        Spaces();
        if (input_.startsWith(u"\\displaystyle") || input_.startsWith(u"\\textstyle")) {
            Take();
            const auto style = Name();
            Require(style == "displaystyle" || style == "textstyle");
        }
        while (!input_.empty() && Peek() != '}') {
            if (fenced && input_.startsWith(u"\\right") &&
                (input_.size() == 6 || !input_[6].isLetter())) break;
            Require(--remaining_ >= 0);
            Atom base, sub, sup;
            if (Peek() == '{') base = Group(depth);
            else if (Peek() == '\\') { Take(); base = Command(depth); }
            else base = Literal(Take());
            Spaces();
            while (Peek() == '^' || Peek() == '_' || Peek() == '\'') {
                Require(--remaining_ >= 0);
                const auto op = Take();
                auto& target = op == '_' ? sub : sup;
                Require(!target);
                if (op == '\'') {
                    auto primes = std::make_shared<tex::RowAtom>();
                    primes->add(tex::SymbolAtom::get("prime"));
                    while (Peek() == '\'') {
                        Require(primes->size() < 3);
                        Take();
                        primes->add(tex::SymbolAtom::get("prime"));
                    }
                    target = primes;
                } else target = Script(depth);
                Spaces();
            }
            if (sub || sup) base = std::make_shared<tex::ScriptsAtom>(base, sub, sup);
            row->add(base);
        }
        Require(row->size() > 0);
        if (fenced) {
            Require(input_.startsWith(u"\\right"));
            input_.slice(6);
        }
        return row;
    }
public:
    explicit FormulaReader(QStringView input) : input_(input) {}
    Atom Read() {
        Require(!input_.empty() && input_.size() <= 2048);
        for (auto c : input_) Require(c.unicode() >= 32 && c.unicode() <= 126);
        auto root = Sequence(0);
        Require(input_.empty());
        return root;
    }
};
class PathGraphics final:public tex::Graphics2D {
public:
    QPainterPath path;
    tex::Font_qt defaultFont{"Serif",tex::PLAIN,20};
    const tex::Font* font{&defaultFont};
    tex::Stroke stroke;
    tex::color color{0xff000000};
    QTransform transform;
    float scaleX{1},scaleY{1};
    void add(const QPainterPath& p) {
        if(p.elementCount()>200000 || path.elementCount()>200000-p.elementCount())
            throw std::runtime_error("Formula path exceeds its bound.");
        const auto mapped = transform.map(p);
        const auto bounds = mapped.controlPointRect();
        if (!std::isfinite(bounds.x()) || !std::isfinite(bounds.y()) ||
            !std::isfinite(bounds.width()) || !std::isfinite(bounds.height()) ||
            std::abs(bounds.x()) > 32768 || std::abs(bounds.y()) > 32768 ||
            bounds.width() > 32768 || bounds.height() > 32768)
            throw std::runtime_error("Formula coordinates exceed their bounds.");
        path.addPath(mapped);
    }
    void setColor(tex::color c) override {color=c;}
    tex::color getColor() const override {return color;}
    void setStroke(const tex::Stroke& s) override {stroke=s;}
    const tex::Stroke& getStroke() const override {return stroke;}
    void setStrokeWidth(float w) override {stroke.lineWidth=w;}
    void setFont(const tex::Font* f) override {font=f;}
    const tex::Font* getFont() const override {return font;}
    void translate(float x,float y) override {transform.translate(x,y);}
    void scale(float x,float y) override {transform.scale(x,y);scaleX*=x;scaleY*=y;}
    void rotate(float a) override {transform.rotateRadians(a);}
    void rotate(float a,float x,float y) override {translate(x,y);rotate(a);translate(-x,-y);}
    void reset() override {transform.reset();scaleX=scaleY=1;}
    float sx() const override {return scaleX;}
    float sy() const override {return scaleY;}
    void drawChar(wchar_t c,float x,float y) override {drawText(std::wstring(1,c),x,y);}
    void drawText(const std::wstring& text,float x,float y) override {
        const auto* qtFont=dynamic_cast<const tex::Font_qt*>(font);
        if(!qtFont)throw std::runtime_error("Unsupported formula font.");
        QPainterPath p;p.addText(QPointF(x,y),qtFont->getQFont(),QString::fromStdWString(text));add(p);
    }
    void outline(const QPainterPath& p) {
        if (!std::isfinite(stroke.lineWidth) || stroke.lineWidth > 16384)
            throw std::runtime_error("Invalid formula stroke.");
        QPainterPathStroker pen;pen.setWidth(stroke.lineWidth>0?stroke.lineWidth:1);
        pen.setCapStyle(Qt::FlatCap);pen.setJoinStyle(Qt::MiterJoin);add(pen.createStroke(p));
    }
    void drawLine(float x,float y,float x2,float y2) override {QPainterPath p;p.moveTo(x,y);p.lineTo(x2,y2);outline(p);}
    void drawRect(float x,float y,float w,float h) override {QPainterPath p;p.addRect(x,y,w,h);outline(p);}
    void fillRect(float x,float y,float w,float h) override {QPainterPath p;p.addRect(x,y,w,h);add(p);}
    void drawRoundRect(float x,float y,float w,float h,float rx,float ry) override {QPainterPath p;p.addRoundedRect(QRectF(x,y,w,h),rx,ry);outline(p);}
    void fillRoundRect(float x,float y,float w,float h,float rx,float ry) override {QPainterPath p;p.addRoundedRect(QRectF(x,y,w,h),rx,ry);add(p);}
};
}
Layout Typeset(const QString& latex) {
    Layout result;
    try {
        static std::mutex mutex;std::lock_guard lock(mutex);
        static const bool initialized=[] {
            InitializeMathResources();tex::LaTeX::init(":/okuflow-math");tex::LaTeX::setDebug(false);return true;
        }();
        Q_UNUSED(initialized);
        const auto root = FormulaReader(latex).Read();
        tex::TeXRenderBuilder builder;
        std::unique_ptr<tex::TeXRender> render(builder.setStyle(tex::TexStyle::display)
            .setTextSize(64).setForeground(0xff000000).build(root));
        if(!render || render->getWidth()<=0 || render->getHeight()<=0 ||
           render->getWidth()>16384 || render->getHeight()>16384)throw std::runtime_error("Formula layout exceeds its bound.");
        PathGraphics graphics;render->draw(graphics,0,0);
        if(graphics.path.isEmpty())throw std::runtime_error("Formula has no supported vector layout.");
        const auto bounds=graphics.path.boundingRect();
        if(!bounds.isValid() || !std::isfinite(bounds.x()) || !std::isfinite(bounds.y()) ||
           !std::isfinite(bounds.width()) || !std::isfinite(bounds.height()) ||
           bounds.width()<0.001 || bounds.height()<0.001 ||
           bounds.width()>16384 || bounds.height()>16384)throw std::runtime_error("Formula vector bounds are invalid.");
        QTransform normalize;normalize.scale(1/bounds.width(),1/bounds.height());normalize.translate(-bounds.x(),-bounds.y());
        result.path=std::make_shared<QPainterPath>(normalize.map(graphics.path));
        result.size=bounds.size();
    } catch(const std::exception& error) {result.error=QString::fromUtf8(error.what());}
    return result;
}
} // namespace okuflow::uct::formula
