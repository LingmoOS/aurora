// Copyright 2026 LingmoOS Contributors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/dock/dock_tooltip.h"

#include <algorithm>
#include <cmath>

#include "shell/dock/dock.h"
#include "shell/dock/dock_window.h"
#include "shell/shell_data.h"
#include "shell/shell_host.h"
#include "shell/shell_window.h"
#include "ui/animation.h"
#include "ui/image.h"
#include "ui/motion.h"
#include "ui/bubble_shape.h"
#include "ui/embedded_window.h"
#include "ui/label.h"
#include "ui/painter.h"
#include "ui/theme.h"
#include "ui/window.h"

namespace Lingmo::Shell {

namespace {

// The bubble's picture, in logical pixels: wide enough to recognise a window
// by, never tall enough to cover the dock.
constexpr double kPreviewWidth = 224;
constexpr double kPreviewMinHeight = 72;
constexpr double kPreviewMaxHeight = 168;

// Unpremultiplied 0xAARRGGBB, as Painter::drawImage takes it. The picture is
// scaled to what a 224 px bubble can use first: the conversion is per pixel,
// and a 4K window would cost more than the preview is worth.
ui::Image toImage(const ui::Bitmap &source)
{
    constexpr int kMaxWidth = 512;
    ui::Bitmap bitmap = source;
    if (bitmap.width() > kMaxWidth) {
        const double factor = double(kMaxWidth) / bitmap.width();
        bitmap = bitmap.scaled({kMaxWidth, std::max(1, int(std::lround(bitmap.height() * factor)))}, true);
    }
    const ui::Bitmap rgba = bitmap.converted(ui::Bitmap::Format::Rgba8888Premultiplied);
    ui::Image image(rgba.width(), rgba.height());
    if (image.isNull())
        return image;
    for (int y = 0; y < rgba.height(); ++y) {
        const uint8_t *line = rgba.constScanLine(y);
        uint32_t *out = image.bits() + size_t(y) * rgba.width();
        for (int x = 0; x < rgba.width(); ++x) {
            const uint8_t *pixel = line + size_t(x) * 4;
            const uint32_t a = pixel[3];
            const auto channel = [a](uint32_t value) {
                return a ? std::min<uint32_t>(255, (value * 255 + a / 2) / a) : 0;
            };
            out[x] = a << 24 | channel(pixel[0]) << 16 | channel(pixel[1]) << 8 | channel(pixel[2]);
        }
    }
    return image;
}

} // namespace

// The window's picture above the name, fitted and rounded as the dock draws a
// minimized window's thumbnail.
class DockPreviewImage : public ui::View
{
public:
    void setImage(const ui::Bitmap &bitmap)
    {
        m_image = toImage(bitmap);
        requestPaint();
    }

    void clear()
    {
        m_image = ui::Image();
        requestPaint();
    }

    void paint(ui::Painter &painter) override
    {
        if (m_image.isNull())
            return;
        const ui::RectF box = localRect();
        if (box.width <= 0 || box.height <= 0)
            return;
        const double aspect = double(m_image.width()) / std::max(1, m_image.height());
        const bool wide = box.width / box.height < aspect;
        const double width = wide ? box.width : box.height * aspect;
        const double height = wide ? box.width / aspect : box.height;
        const ui::RectF fitted {box.x + (box.width - width) / 2, box.y + (box.height - height) / 2,
                                width, height};
        const double radius = std::min(8.0, std::min(fitted.width, fitted.height) / 2);
        painter.save();
        painter.clipRoundedRect(fitted, radius);
        painter.drawImage(m_image, fitted);
        painter.restore();
    }

private:
    ui::Image m_image;
};

DockTooltip::DockTooltip(DockWindow *dock, Shell *shell)
    : m_dock(dock)
    , m_shell(shell)
{
}

DockTooltip::~DockTooltip()
{
    m_fade.reset();
    m_window.reset();
}

bool DockTooltip::isShown() const
{
    return m_window && !m_window->isHidden();
}

void DockTooltip::hide()
{
    if (m_fade)
        m_fade->stop();
    if (m_window)
        m_window->hide();
}

void DockTooltip::applyFade()
{
    if (m_content)
        m_content->setOpacity(m_progress);
    if (!m_window || m_glassRegion.isEmpty())
        return;
    ShellWindow *popup =
            m_shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(m_window.get()));
    if (!popup)
        return;
    render::GlassParams glass = m_glass;
    glass.opacity = float(m_progress);
    popup->setBackgroundBlur(m_glassRegion, m_glassRadius, glass, m_glassShape);
}

void DockTooltip::show(const std::string &text, const base::PointF &target)
{
    present(text, nullptr, 1.0, target);
}

void DockTooltip::showPreview(const ui::Bitmap &image, double aspect, const std::string &text,
                              const base::PointF &target)
{
    present(text, &image, aspect, target);
}

void DockTooltip::present(const std::string &text, const ui::Bitmap *image, double aspect,
                          const base::PointF &target)
{
    m_text = text;
    if (text.empty()) {
        hide();
        return;
    }
    const DockSettings::Direction direction = m_dock->dock().settings().direction();
    const bool across = direction != DockSettings::Bottom;
    const ui::Theme &theme = ui::Theme::current();
    ui::BubbleShape bubble;
    bubble.radius = theme.mediumRadius;
    bubble.continuousCorners = true;
    // Beside a side dock the text's height leaves no room for an arrow
    // between the corners, so the bubble goes without one.
    bubble.arrowEdge = across ? ui::BubbleShape::Edge::None : ui::BubbleShape::Edge::Bottom;

    // The label's size decides the bubble's, before any window is made.
    if (!m_measure) {
        m_measure = m_dock->window()->window()->contentView()->addChild<ui::Label>();
        m_measure->setElide(ui::Label::Elide::None);
        m_measure->setVisible(false);
    }
    m_measure->setText(text);
    const ui::SizeF textSize = m_measure->sizeHint();
    const double padding = theme.largeSpacing;

    // The picture sits above the name in a fixed box, the window fitted
    // inside it: a tall window gets narrow rather than a taller bubble.
    const bool picture = image && !image->isNull();
    double pictureWidth = 0;
    double pictureHeight = 0;
    if (picture) {
        const double sourceAspect = aspect > 0 && std::isfinite(aspect)
                ? aspect
                : double(image->width()) / std::max(1, image->height());
        pictureWidth = kPreviewWidth;
        pictureHeight = std::clamp(std::round(pictureWidth / std::max(0.1, sourceAspect)),
                                   kPreviewMinHeight, kPreviewMaxHeight);
    }

    const double width = std::ceil(std::max({textSize.width + padding * 1.5,
                                             picture ? pictureWidth + 2 * padding : 0.0,
                                             across ? 0.0 : bubble.minimumEdgeLength()}));
    const double height = std::ceil(padding + (picture ? pictureHeight + padding : 0.0)
                                    + textSize.height + (across ? 0.0 : bubble.arrowLength));

    // The bubble, in the dock window's coordinates: beside the dock, centred
    // on the icon, kept inside the work area.
    const base::Rect dock = m_dock->panelRect();
    const base::Rect window = m_dock->window()->geometry();
    const Shell::Output *output = m_shell->output({});
    base::Rect available = output ? m_shell->workArea(*output) : base::Rect();
    available.translate(-window.x(), -window.y());
    const double gap = theme.smallSpacing + (across ? bubble.arrowLength : 0);
    const auto within = [](double position, double size, double start, double length) {
        return std::round(std::max(start, std::min(position - size / 2, start + length - size)));
    };
    double x = 0;
    double y = 0;
    if (across) {
        x = direction == DockSettings::Left ? dock.x() + dock.width() + gap : dock.x() - gap - width;
        y = within(target.y(), height, available.y(), available.height());
    } else {
        x = within(target.x(), width, available.x(), available.width());
        y = dock.y() - gap - height;
    }
    bubble.width = width;
    bubble.height = height;
    bubble.arrowPosition = across ? target.y() - y : target.x() - x;
    const ui::RectF body = bubble.bodyRect();

    ui::PopupPlacement placement;
    placement.anchorRect = {x, y, 1, 1};
    placement.anchor = ui::PopupAnchor::TopLeft;
    placement.gravity = ui::PopupAnchor::BottomRight;
    placement.flipX = placement.flipY = placement.slide = false;
    if (!m_window) {
        m_window = ui::Window::createPopup(m_dock->window()->window(), placement, false);
        auto content = std::make_unique<ui::View>();
        m_image = content->addChild<DockPreviewImage>();
        m_label = content->addChild<ui::Label>();
        m_label->setElide(ui::Label::Elide::None);
        m_content = content.get();
        m_window->setContentView(std::move(content));
        m_window->resize({width, height});
    } else {
        m_window->resize({width, height});
        m_window->setPopupPlacement(placement);
    }
    m_label->setText(text);
    m_hasImage = picture;
    if (picture) {
        m_image->setImage(*image);
        m_image->setVisible(true);
        m_image->setGeometry({body.x + (body.width - pictureWidth) / 2, body.y + padding,
                              pictureWidth, pictureHeight});
    } else {
        m_image->setVisible(false);
        m_image->clear();
    }
    // The picture and the name as one block, centred in the body.
    const double stack = picture ? pictureHeight + padding : 0;
    m_label->setGeometry({body.x + (body.width - textSize.width) / 2,
                          body.y + (body.height - stack - textSize.height) / 2 + stack,
                          textSize.width, textSize.height});
    // A bubble that was not up fades in; one that is moving to the next icon
    // stays whole.
    const bool appearing = !isShown();
    m_window->show();

    // The glass is the body; the arrow outside it continues the glass, and
    // the outline follows the whole bubble.
    ShellWindow *popup =
            m_shell->host()->windowFor(static_cast<ui::EmbeddedWindow *>(m_window.get()));
    if (!popup)
        return;
    const render::GlassParams glass = theme.darkMode ? popupGlass(0.17, 0.17, 0.19, 0.6)
                                                     : popupGlass(1, 1, 1, 0.6);
    const base::Rect region(int(std::floor(body.x)), int(std::floor(body.y)), int(std::ceil(body.width)),
                            int(std::ceil(body.height)));
    const double radius = std::min(bubble.radius, std::min(body.width, body.height) / 2);
    m_glass = glass;
    m_glassRegion = region;
    m_glassRadius = int(std::lround(radius));
    m_glassShape = bubble.path();

    if (appearing) {
        if (!m_fade) {
            m_fade = std::make_unique<ui::Animation>(m_window.get());
            // Opacity only: the bubble's own material carries the arrival, so
            // the fade is the shell's effects spring, not a move.
            m_fade->setSpring(ui::Motion::fade());
            m_fade->onUpdate = [this](double value) {
                m_progress = value;
                applyFade();
            };
            m_fade->onFinished = [this] {
                m_progress = 1;
                applyFade();
            };
        }
        m_progress = 0;
        m_fade->stop();
        m_fade->start();
    } else if (!m_fade || !m_fade->isRunning()) {
        m_progress = 1;
    }
    applyFade();
}

} // namespace Lingmo::Shell
