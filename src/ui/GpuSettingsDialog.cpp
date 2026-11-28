#include "ui/GpuSettingsDialog.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QLabel>
#include <QPushButton>
#include <QSettings>

namespace mistercast {

GpuVideoOptions loadGpuOptions()
{
    QSettings settings;
    settings.beginGroup(QStringLiteral("videoGpu"));
    GpuVideoOptions options;
    options.backend = static_cast<GpuVideoOptions::Backend>(std::min(settings.value("backend", 0).toUInt(), 2u));
    options.device = settings.value("device").toString().toStdString();
    options.dmaBuf = settings.value("dmaBuf", true).toBool();
    options.fallback = settings.value("fallback", true).toBool();
    options.asynchronous = settings.value("asynchronous", true).toBool();
    options.validation = settings.value("validation", false).toBool();
    options.framesInFlight = std::clamp(settings.value("framesInFlight", 1).toUInt(), 1u, 3u);
    options.preset = std::min(settings.value("preset", 0).toUInt(), 5u);
    options.execution = std::min(settings.value("execution", 0).toUInt(), 3u);
    options.storage = std::min(settings.value("storage", 0).toUInt(), 2u);
    options.workgroup = settings.value("workgroup", 0).toUInt();
    if (options.workgroup != 32 && options.workgroup != 64 && options.workgroup != 128) options.workgroup = 0;
    options.gamma = settings.value("gamma", false).toBool();
    options.offsetX = std::clamp(settings.value("offsetX", 0.).toDouble(), -16384., 16384.);
    options.offsetY = std::clamp(settings.value("offsetY", 0.).toDouble(), -16384., 16384.);
    return options;
}

void showGpuSettings(QWidget* parent, GpuVideoOptions& options, const QString& status)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(QObject::tr("Video Processing Settings"));
    auto* form = new QFormLayout(&dialog);
    auto* active = new QLabel(status, &dialog);
    active->setWordWrap(true);
    active->setTextInteractionFlags(Qt::TextSelectableByMouse);
    form->addRow(QObject::tr("Active pipeline"), active);
    const auto combo = [&](const QString& label, const QStringList& names) {
        auto* control = new QComboBox(&dialog);
        control->addItems(names);
        form->addRow(label, control);
        return control;
    };
    auto* backend = combo(QObject::tr("AVIR processing backend"), {"Automatic", "Vulkan GPU", "CPU"});
    auto* device = combo(QObject::tr("Vulkan device"), {});
    device->addItem(QObject::tr("Automatic"), QString{});
    for (const auto& info : GpuVideo::devices())
        device->addItem(QString::fromStdString(info.name), QString::fromStdString(info.id));
    if (!options.device.empty() && device->findData(QString::fromStdString(options.device)) < 0)
        device->addItem(QObject::tr("Unavailable device"), QString::fromStdString(options.device));
    const auto check = [&](const QString& label) {
        auto* control = new QCheckBox(&dialog);
        form->addRow(label, control);
        return control;
    };
    auto* memory = combo(QObject::tr("Capture memory on next source selection"),
        {"Automatic (prefer DMA-BUF)", "Shared memory"});
    auto* fallback = check(QObject::tr("GPU failure fallback"));
    auto* asynchronous = check(QObject::tr("Async readback"));
    auto* validation = check(QObject::tr("Vulkan validation logging"));
    auto* slotsControl = combo(QObject::tr("Frames in flight"), {"1", "2", "3"});
    auto* preset = combo(QObject::tr("AVIR preset"),
        {"Default", "Low Ringing", "Ultra Low Ringing", "Low", "High", "Ultra"});
    auto* execution = combo(QObject::tr("AVIR execution"), {"Automatic", "Staged", "Fused", "Retain decimation"});
    auto* storage = combo(QObject::tr("Intermediate storage"), {"Automatic", "Buffer", "RGBA32F image"});
    auto* group = combo(QObject::tr("Workgroup size"), {"Automatic", "32", "64", "128"});
    auto* gamma = check(QObject::tr("AVIR sRGB filtering"));
    const auto offset = [&](const QString& name) {
        auto* control = new QDoubleSpinBox(&dialog);
        control->setRange(-16384, 16384);
        control->setDecimals(4);
        control->setSingleStep(.125);
        form->addRow(name, control);
        return control;
    };
    auto* x = offset(QObject::tr("AVIR fractional X offset"));
    auto* y = offset(QObject::tr("AVIR fractional Y offset"));
    const auto setControls = [&](const GpuVideoOptions& value) {
        backend->setCurrentIndex(static_cast<int>(value.backend));
        device->setCurrentIndex(std::max(0, device->findData(QString::fromStdString(value.device))));
        memory->setCurrentIndex(value.dmaBuf ? 0 : 1);
        fallback->setChecked(value.fallback);
        asynchronous->setChecked(value.asynchronous);
        validation->setChecked(value.validation);
        slotsControl->setCurrentIndex(value.framesInFlight - 1);
        preset->setCurrentIndex(value.preset);
        execution->setCurrentIndex(value.execution);
        storage->setCurrentIndex(value.storage);
        group->setCurrentIndex(std::max(0, group->findText(QString::number(value.workgroup))));
        gamma->setChecked(value.gamma);
        x->setValue(value.offsetX);
        y->setValue(value.offsetY);
    };
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel |
                                        QDialogButtonBox::RestoreDefaults, &dialog);
    form->addRow(buttons);
    const auto updateCompatibility = [&] {
        const bool imageSupported = execution->currentIndex() == 0 || execution->currentIndex() == 2;
        if (!imageSupported && storage->currentIndex() == 2) storage->setCurrentIndex(0);
        storage->setEnabled(imageSupported);
    };
    QObject::connect(execution, &QComboBox::currentIndexChanged, &dialog, updateCompatibility);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QObject::connect(buttons->button(QDialogButtonBox::RestoreDefaults), &QPushButton::clicked, &dialog,
                     [&] { setControls({}); });
    setControls(options);
    updateCompatibility();
    if (dialog.exec() != QDialog::Accepted) return;
    options.backend = static_cast<GpuVideoOptions::Backend>(backend->currentIndex());
    options.device = device->currentData().toString().toStdString();
    options.dmaBuf = memory->currentIndex() == 0;
    options.fallback = fallback->isChecked();
    options.asynchronous = asynchronous->isChecked();
    options.validation = validation->isChecked();
    options.framesInFlight = slotsControl->currentIndex()+1;
    options.preset = preset->currentIndex();
    options.execution = execution->currentIndex();
    options.storage = storage->currentIndex();
    options.workgroup = group->currentText().toUInt();
    options.gamma = gamma->isChecked();
    options.offsetX = x->value();
    options.offsetY = y->value();
    QSettings settings;
    settings.beginGroup(QStringLiteral("videoGpu"));
    settings.setValue("backend", backend->currentIndex());
    settings.setValue("device", device->currentData());
    settings.setValue("dmaBuf", options.dmaBuf);
    settings.setValue("fallback", options.fallback);
    settings.setValue("asynchronous", options.asynchronous);
    settings.setValue("validation", options.validation);
    settings.setValue("framesInFlight", options.framesInFlight);
    settings.setValue("preset", options.preset);
    settings.setValue("execution", options.execution);
    settings.setValue("storage", options.storage);
    settings.setValue("workgroup", options.workgroup);
    settings.setValue("gamma", options.gamma);
    settings.setValue("offsetX", options.offsetX);
    settings.setValue("offsetY", options.offsetY);
}

} // namespace mistercast
