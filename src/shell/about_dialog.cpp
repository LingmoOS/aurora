// Copyright 2026 LingmoOS Contributors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "shell/about_dialog.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>

#include "base/event_loop.h"
#include "base/i18n.h"
#include "compositor/surface.h"
#include "core/main_loop.h"
#include "shell/shell.h"
#include "shell/shell_window.h"
#include "ui/dialog_window.h"
#include "ui/embedded_window.h"
#include "ui/icon.h"
#include "ui/keys.h"
#include "ui/label.h"
#include "ui/painter.h"
#include "ui/theme.h"
#include "ui/view.h"
#include "wm/shell_surface.h"

using Lingmo::i18n::tr;

namespace Lingmo::Shell {

// --- System facts, read like the Settings About page does ---

namespace {

std::string unquoted(std::string value)
{
    if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') && value.back() == value.front())
        value = value.substr(1, value.size() - 2);
    std::string result;
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '\\' && i + 1 < value.size())
            ++i;
        result += value[i];
    }
    return result;
}

std::string osRelease(const char *key)
{
    std::ifstream file("/etc/os-release");
    if (!file)
        return {};
    std::string line;
    while (std::getline(file, line)) {
        if (line.rfind(key, 0) == 0 && line.size() > std::strlen(key) && line[std::strlen(key)] == '=')
            return unquoted(line.substr(std::strlen(key) + 1));
    }
    return {};
}

// The system's display name: PRETTY_NAME, else NAME.
std::string systemName()
{
    std::string name = osRelease("PRETTY_NAME");
    if (!name.empty())
        return name;
    return osRelease("NAME");
}

// The release number: VERSION_ID, else VERSION, else the kernel release.
std::string systemVersion()
{
    std::string version = osRelease("VERSION_ID");
    if (!version.empty())
        return version;
    version = osRelease("VERSION");
    if (!version.empty())
        return version;
    utsname system;
    return uname(&system) == 0 ? system.release : std::string();
}

std::string firmwareString(const char *path)
{
    std::ifstream file(path);
    if (!file)
        return {};
    std::stringstream stream;
    stream << file.rdbuf();
    std::string value = stream.str();
    const size_t end = value.find_last_not_of(std::string(" \t\n\0", 4));
    value.erase(end == std::string::npos ? 0 : end + 1);
    const size_t begin = value.find_first_not_of(" \t");
    return begin == std::string::npos ? std::string() : value.substr(begin);
}

std::string lowercase(std::string value)
{
    for (char &c : value)
        c = std::tolower(static_cast<unsigned char>(c));
    return value;
}

bool isPlaceholder(const std::string &value)
{
    static const char *const placeholders[] = {
        "",
        "to be filled by o.e.m.",
        "system product name",
        "system manufacturer",
        "default string",
        "not applicable",
        "not specified",
        "o.e.m.",
        "none",
    };
    const std::string lowered = lowercase(value);
    for (const char *placeholder : placeholders) {
        if (lowered == placeholder)
            return true;
    }
    return false;
}

// Vendor + product family from the firmware tables; empty when unknown.
std::string computerModel()
{
    const std::string vendor = firmwareString("/sys/class/dmi/id/sys_vendor");
    const std::string family = firmwareString("/sys/class/dmi/id/product_family");
    const std::string product = firmwareString("/sys/class/dmi/id/product_name");
    std::string model = !isPlaceholder(family) ? family : !isPlaceholder(product) ? product : std::string();
    if (model.empty())
        return {};
    if (isPlaceholder(vendor))
        return model;
    const std::string vendorWord = lowercase(vendor.substr(0, vendor.find(' ')));
    const std::string loweredModel = lowercase(model);
    if (loweredModel.rfind(vendorWord, 0) == 0
        && (loweredModel.size() == vendorWord.size() || loweredModel[vendorWord.size()] == ' '))
        return model;
    return vendor + " " + model;
}

// Total physical memory, in the largest whole unit that fits.
std::string memorySize()
{
    struct sysinfo info;
    if (sysinfo(&info) != 0)
        return {};
    const double bytes = double(info.totalram) * info.mem_unit;
    static const char *const units[] = {"B", "KB", "MB", "GB", "TB"};
    double size = bytes;
    int unit = 0;
    while (size >= 1024 && unit < 4) {
        size /= 1024;
        ++unit;
    }
    char number[32];
    std::snprintf(number, sizeof(number), "%.0f", size);
    return std::string(number) + " " + units[unit];
}

// The total size of the root file system, in the largest whole unit.
std::string diskSize()
{
    struct statvfs root;
    if (statvfs("/", &root) != 0)
        return {};
    const double bytes = double(root.f_blocks) * root.f_frsize;
    static const char *const units[] = {"B", "KB", "MB", "GB", "TB"};
    double size = bytes;
    int unit = 0;
    while (size >= 1024 && unit < 4) {
        size /= 1024;
        ++unit;
    }
    char number[32];
    std::snprintf(number, sizeof(number), "%.0f", size);
    return std::string(number) + " " + units[unit];
}

// As Qt names the machine: arm64 for aarch64, i386 for i?86.
std::string architecture()
{
    utsname system;
    if (uname(&system) != 0)
        return {};
    const std::string machine = system.machine;
    if (machine == "aarch64")
        return "arm64";
    if (machine == "i486" || machine == "i586" || machine == "i686")
        return "i386";
    return machine;
}

// "chip" line: the machine model, else the CPU architecture.
std::string chipText()
{
    const std::string model = computerModel();
    if (!model.empty())
        return model;
    const std::string arch = architecture();
    return arch.empty() ? tr("Unknown") : arch;
}

} // namespace

// --- The card's content ---

class AboutDialog::Content final : public ui::View
{
public:
    explicit Content(AboutDialog *dialog)
    {
        m_logo = addChild<ui::ThemeIcon>("systemlogo", kLogoSize);
        m_logo->setThemeSize(int(kLogoSize));

        m_name = addChild<ui::Label>(systemName());
        m_name->setFontSize(kTitleSize);
        m_name->setWeight(700);
        m_name->setTextAlignment(ui::Label::TextAlignment::Center);

        const std::string version = systemVersion();
        m_version = addChild<ui::Label>(version.empty() ? std::string()
                                                       : Lingmo::i18n::format(
                                                                 tr("Version {version}"),
                                                                 {{"version", version}}));
        m_version->setFontSize(kBodySize);
        m_version->setColor(ui::ColorId::DisabledText);
        m_version->setTextAlignment(ui::Label::TextAlignment::Center);

        m_chipKey = addChild<ui::Label>(tr("Chip"));
        m_chipValue = addChild<ui::Label>(chipText());
        m_memoryKey = addChild<ui::Label>(tr("Memory"));
        m_memoryValue = addChild<ui::Label>(memorySize());
        m_diskKey = addChild<ui::Label>(tr("Startup Disk"));
        m_diskValue = addChild<ui::Label>(diskSize());
        for (ui::Label *key : {m_chipKey, m_memoryKey, m_diskKey}) {
            key->setFontSize(kBodySize);
            key->setColor(ui::ColorId::DisabledText);
        }
        for (ui::Label *value : {m_chipValue, m_memoryValue, m_diskValue}) {
            value->setFontSize(kBodySize);
            value->setTextAlignment(ui::Label::TextAlignment::Right);
            value->setElide(ui::Label::Elide::Right);
        }

        m_more = addChild<ui::DialogButton>(tr("More information…"));
        m_more->onClicked = [dialog] {
            dialog->close();
            dialog->m_shell->openSettings({"-m", "about"});
        };
    }

    double width() const
    {
        // The widest value caps the card; the facts' values are short, so a
        // fixed comfortable width suffices.
        return kWidth;
    }

    double height() const
    {
        return std::ceil(kMargin + kLogoSize + kLogoGap + kTitleHeight + kVersionGap + kBodyHeight
                         + kFactsGap + 3 * kFactHeight + kMoreGap + kButtonHeight + kMargin);
    }

    bool acceptsPointer() const override { return true; }

protected:
    void layout() override
    {
        const double width = geometry().width;
        double y = kMargin;

        m_logo->setGeometry({(width - kLogoSize) / 2, y, kLogoSize, kLogoSize});
        y += kLogoSize + kLogoGap;

        m_name->setGeometry({kMargin, y, width - 2 * kMargin, kTitleHeight});
        y += kTitleHeight + kVersionGap;

        m_version->setGeometry({kMargin, y, width - 2 * kMargin, kBodyHeight});
        y += kBodyHeight + kFactsGap;

        const double keyWidth = kKeyWidth;
        const double valueWidth = width - 2 * kMargin - keyWidth - kFactSpacing;
        const auto placeRow = [&](ui::Label *key, ui::Label *value) {
            key->setGeometry({kMargin, y, keyWidth, kBodyHeight});
            value->setGeometry({kMargin + keyWidth + kFactSpacing, y, valueWidth, kBodyHeight});
            y += kFactHeight;
        };
        placeRow(m_chipKey, m_chipValue);
        placeRow(m_memoryKey, m_memoryValue);
        placeRow(m_diskKey, m_diskValue);
        y += kMoreGap;

        const double buttonWidth = m_more->sizeHint().width;
        m_more->setGeometry({(width - buttonWidth) / 2, y, buttonWidth, kButtonHeight});
    }

    void paint(ui::Painter &painter) override
    {
        painter.fillRect(localRect(), ui::Theme::current().secondBackground);
    }

private:
    static constexpr double kWidth = 340;
    static constexpr double kMargin = 24;
    static constexpr double kLogoSize = 72;
    static constexpr double kLogoGap = 16;
    static constexpr double kTitleSize = 20;
    static constexpr double kTitleHeight = 26;
    static constexpr double kBodySize = 13;
    static constexpr double kBodyHeight = 18;
    static constexpr double kVersionGap = 2;
    static constexpr double kFactsGap = 24;
    static constexpr double kFactHeight = 28;
    static constexpr double kFactSpacing = 20;
    static constexpr double kKeyWidth = 96;
    static constexpr double kMoreGap = 20;
    static constexpr double kButtonHeight = 32;

    ui::ThemeIcon *m_logo;
    ui::Label *m_name;
    ui::Label *m_version;
    ui::Label *m_chipKey;
    ui::Label *m_chipValue;
    ui::Label *m_memoryKey;
    ui::Label *m_memoryValue;
    ui::Label *m_diskKey;
    ui::Label *m_diskValue;
    ui::DialogButton *m_more;
};

AboutDialog::AboutDialog(Shell *shell)
    : m_shell(shell)
{
}

AboutDialog::~AboutDialog() = default;

bool AboutDialog::isOpen() const
{
    return m_window && m_window->isShown();
}

void AboutDialog::show()
{
    if (m_window) {
        m_window->show();
        m_window->activate();
        return;
    }
    m_window = std::make_unique<ShellWindow>(m_shell, wm::WindowRole::Normal);
    m_window->setDialog(true);
    auto content = std::make_unique<Content>(this);
    m_content = content.get();
    m_window->setContentView(std::move(content));
    m_window->surface()->setAlwaysOnTop(true);
    m_window->onCloseRequested = [this] { close(); };
    ui::EmbeddedWindow *window = m_window->window();
    window->addShortcut(ui::NoModifier, ui::key::Escape, [this] { close(); });
    m_window->shellSurface()->setTitle(tr("About This Computer"));
    m_window->setSize(base::Size(int(m_content->width()), int(m_content->height())));
    m_window->show();
    m_window->activate();
}

void AboutDialog::close()
{
    if (!m_window)
        return;
    m_window->hide();
    std::shared_ptr<ShellWindow> doomed(std::move(m_window));
    m_content = nullptr;
    core::mainLoop()->post([doomed] {});
}

} // namespace Lingmo::Shell
