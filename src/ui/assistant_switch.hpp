#pragma once

#include "okuflow/ui/theme_contrast.hpp"

#include <QCheckBox>
#include <QPainter>
#include <QStyle>

namespace okuflow {

// Both chat switches retain Qt's checkable role and Space key behavior.
// The camera has an adjacent label. The picker includes its own label.
class ChatSwitch final : public QCheckBox {
public:
    enum class Kind { Camera, AssistantControl };
    explicit ChatSwitch(Kind kind) : kind_(kind)
    {
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
        setSizePolicy(QSizePolicy::Preferred,QSizePolicy::Fixed);
        setMinimumHeight(44);
    }

    QSize sizeHint() const override
    {
        if (kind_==Kind::Camera) return {80,44};
        return {fontMetrics().horizontalAdvance(text())+72,qMax(44,fontMetrics().height()+16)};
    }

    QSize minimumSizeHint() const override
    {
        if (kind_==Kind::Camera) return sizeHint();
        return {110,sizeHint().height()};
    }

protected:
    void nextCheckState() override
    {
        // A permission request is not a grant. Only a confirmed settings
        // change may update the displayed or accessible state.
        if (kind_==Kind::Camera) QCheckBox::nextCheckState();
    }

    bool hitButton(const QPoint& point) const override { return rect().contains(point); }

    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const auto group=isEnabled()?QPalette::Active:QPalette::Disabled;
        const bool camera=kind_==Kind::Camera;
        const auto ink=palette().color(group,camera?QPalette::ButtonText:QPalette::WindowText);
        const auto visual=[this](QRect area){return QStyle::visualRect(layoutDirection(),rect(),area);};
        const int x=width()-(camera?48:52), y=(height()-24)/2;
        if (camera) {
            icon().paint(&p,visual({6,y+2,20,20}),Qt::AlignCenter,isEnabled()?QIcon::Normal:QIcon::Disabled);
        } else {
            const auto label=visual({8,0,x-20,height()});
            p.setPen(ink);
            p.drawText(label,Qt::AlignLeading|Qt::AlignVCenter|Qt::TextSingleLine,
                fontMetrics().elidedText(text(),Qt::ElideMiddle,label.width()));
        }
        const auto fill=palette().color(group,isChecked()?QPalette::Highlight:QPalette::Button);
        auto thumb=palette().color(group,isChecked()?QPalette::HighlightedText:QPalette::ButtonText);
        if (theme_contrast::ContrastRatio(fill,thumb)<3.0)
            thumb=theme_contrast::ContrastRatio(fill,Qt::white)>theme_contrast::ContrastRatio(fill,Qt::black)
                ?Qt::white:Qt::black;
        p.setPen(QPen(ink,1.5));
        p.setBrush(fill);
        p.drawRoundedRect(visual({x,y,44,24}),12,12);
        p.setPen(Qt::NoPen);
        p.setBrush(thumb);
        p.drawEllipse(visual({x+(isChecked()?23:3),y+3,18,18}));
        if (hasFocus()) {
            p.setPen(QPen(palette().color(QPalette::Highlight),3));
            p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(rect().adjusted(2,2,-2,-2),6,6);
        }
    }
private:
    const Kind kind_;
};

} // namespace okuflow
