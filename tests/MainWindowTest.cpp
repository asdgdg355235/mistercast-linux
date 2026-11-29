#include "ui/MainWindow.h"
#include "app/CrtGeometryProfile.h"

#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QNetworkInterface>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QSpinBox>
#include <QTemporaryDir>
#include <QtTest>

#include <memory>

using namespace mistercast;

class MainWindowTest final : public QObject {
    Q_OBJECT
private slots:
    void resizeAndViewportProfiles();
    void networkAdapterSelection();
    void inputSettings();
};

void MainWindowTest::resizeAndViewportProfiles()
{
    QTemporaryDir state;
    QVERIFY(state.isValid());
    qputenv("XDG_CONFIG_HOME", state.path().toUtf8());
    QCoreApplication::setOrganizationName("MiSTerCast-Test");
    QCoreApplication::setApplicationName("MainWindowTest");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, state.path());
    const auto manual = Modeline{"Custom", 14.221170, 664, 692, 759, 873, 498, 501, 507, 543, true};
    {
        const auto ownedWindow = std::make_unique<MainWindow>();
        auto& window = *ownedWindow;
        window.show();
        auto* coordinator = window.findChild<StreamingCoordinator*>();
        auto* settings = window.findChild<QScrollArea*>("settingsScroll");
        auto* statuses = window.findChild<QScrollArea*>("statusScroll");
        auto* diagnostics = window.findChild<QCheckBox*>("showDiagnostics");
        auto* log = window.findChild<QPlainTextEdit*>("statusLog");
        auto* width = window.findChild<QSpinBox*>("contentWidth");
        auto* height = window.findChild<QSpinBox*>("contentHeight");
        auto* x = window.findChild<QSpinBox*>("contentX");
        auto* y = window.findChild<QSpinBox*>("contentY");
        auto* enabled = window.findChild<QCheckBox*>("customContent");
        QVERIFY(coordinator && settings && statuses && diagnostics && log && width && height && x && y && enabled);

        coordinator->configureOutput(manual, std::nullopt, {});
        QCOMPARE(coordinator->outputMode().hActive, 664);
        enabled->setChecked(true);
        width->setValue(640);
        height->setValue(480);
        QCOMPARE(x->value(), 12);
        QCOMPARE(y->value(), 9);
        QCOMPARE(coordinator->outputMode(), manual);
        CrtRequest automatic;
        automatic.profile = *crtProfile("ntsc");
        automatic.width = 320;
        automatic.height = 240;
        automatic.scan = CrtScan::Progressive;
        automatic.cadenceHz = 60;
        coordinator->configureOutput(manual, automatic, {});
        QCOMPARE(coordinator->outputMode().hActive, 320);
        QVERIFY(!enabled->isChecked());
        coordinator->configureOutput(manual, std::nullopt, {});
        QVERIFY(enabled->isChecked());
        QCOMPARE(width->value(), 640);

        QApplication::processEvents();
        const auto originalMinimum = window.minimumSizeHint();
        for (const auto size : {QSize(640,480), QSize(480,360), QSize(600,420), QSize(480,360)}) {
            coordinator->streamConnecting(true);
            coordinator->streamStarted();
            diagnostics->setChecked(true);
            coordinator->videoDiagnostics(VideoDiagnostics{});
            coordinator->audioDiagnostics(AudioDiagnostics{});
            coordinator->fpgaDiagnostics(FpgaDiagnostics{});
            const auto longText = QStringLiteral("Latency: 16.667 ms | Processing: 0.217 ms | ").repeated(24);
            coordinator->outputModePreview(longText);
            for (const auto name : {"sourceStatus", "latencyStatus", "audioStatus", "fpgaStatus"}) {
                auto* label = window.findChild<QLabel*>(name);
                QVERIFY(label && label->wordWrap());
                label->setText(longText);
            }
            log->appendPlainText(longText.repeated(10));
            window.resize(size);
            QApplication::processEvents();
            QCOMPARE(window.size(), size);
            QCOMPARE(window.minimumSizeHint(), originalMinimum);
            QVERIFY(statuses->verticalScrollBar()->maximum() > 0);
            QVERIFY(settings->verticalScrollBar()->maximum() > 0);
            settings->ensureWidgetVisible(height);
            QApplication::processEvents();
            QVERIFY(settings->viewport()->rect().contains(height->mapTo(settings->viewport(), height->rect().center())));
            for (const auto name : {"selectSource", "startStreaming", "stopStreaming"}) {
                auto* button = window.findChild<QPushButton*>(name);
                QVERIFY(button && button->isVisible());
                QVERIFY(window.rect().contains(button->mapTo(&window, button->rect().center())));
            }
            diagnostics->setChecked(false);
            QApplication::processEvents();
            QCOMPARE(window.minimumSizeHint(), originalMinimum);
        }
        window.close();
    }
    const auto restored = std::make_unique<MainWindow>();
    restored->show();
    QApplication::processEvents();
    QCOMPARE(restored->size(), QSize(480,360));
    QSettings stored;
    QCOMPARE(loadContentViewport(stored, manual).width, 640);
    restored->move(10000, 10000);
    stored.setValue("mainWindowGeometry", restored->saveGeometry());
    const auto relocated = std::make_unique<MainWindow>();
    relocated->show();
    QApplication::processEvents();
    QVERIFY(relocated->screen()->availableGeometry().contains(relocated->frameGeometry()));
}

void MainWindowTest::networkAdapterSelection()
{
    QTemporaryDir state;
    QVERIFY(state.isValid());
    QCoreApplication::setOrganizationName("MiSTerCast-Test");
    QCoreApplication::setApplicationName("MainWindowTest");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, state.path());
    constexpr auto missing = "mc-test-missing";
    const auto expectedAdapter = qEnvironmentVariable("MISTERCAST_TEST_ADAPTER");
    QString selected;
    {
        const auto window = std::make_unique<MainWindow>();
        auto* adapter = window->findChild<QComboBox*>("networkAdapter");
        auto* host = window->findChild<QLineEdit*>("misterAddress");
        QVERIFY(adapter && host);
        QCOMPARE(adapter->currentIndex(), 0);
        QCOMPARE(adapter->currentText(), "Automatic (system routing)");
        QVERIFY(adapter->currentData().toString().isEmpty());

        auto* form = qobject_cast<QFormLayout*>(adapter->parentWidget()->layout());
        QVERIFY(form);
        int addressRow = -1;
        int adapterRow = -1;
        QFormLayout::ItemRole role;
        form->getWidgetPosition(host, &addressRow, &role);
        form->getWidgetPosition(adapter, &adapterRow, &role);
        QCOMPARE(adapterRow, addressRow + 1);
        QCOMPARE(role, QFormLayout::FieldRole);
        const auto* label = qobject_cast<QLabel*>(form->labelForField(adapter));
        QVERIFY(label);
        QCOMPARE(label->text(), "Network Adapter");

        for (const auto& interface : QNetworkInterface::allInterfaces()) {
            const auto index = adapter->findData(interface.name());
            if (interface.flags().testFlag(QNetworkInterface::IsLoopBack)) {
                QCOMPARE(index, -1);
                continue;
            }
            QVERIFY(index > 0);
            for (const auto& address : interface.addressEntries()) {
                if (address.ip().protocol() == QAbstractSocket::IPv4Protocol)
                    QVERIFY(adapter->itemText(index).contains(address.ip().toString()));
            }
        }
        if (!expectedAdapter.isEmpty()) QVERIFY(adapter->findData(expectedAdapter) > 0);
        if (adapter->count() > 1) {
            adapter->setCurrentIndex(1);
            selected = adapter->currentData().toString();
            QVERIFY(QMetaObject::invokeMethod(window.get(), "refreshNetworkAdapters"));
            QCOMPARE(adapter->currentData().toString(), selected);
            QCOMPARE(QSettings().value("networkAdapter").toString(), selected);
        }

        auto* coordinator = window->findChild<StreamingCoordinator*>();
        QVERIFY(coordinator);
        coordinator->streamConnecting(false);
        QVERIFY(!adapter->isEnabled());
        QVERIFY(QMetaObject::invokeMethod(window.get(), "refreshNetworkAdapters"));
        QVERIFY(!adapter->isEnabled());
        coordinator->streamStopped();
        QVERIFY(adapter->isEnabled());
    }
    if (!selected.isEmpty()) {
        const auto restored = std::make_unique<MainWindow>();
        QCOMPARE(restored->findChild<QComboBox*>("networkAdapter")->currentData().toString(), selected);
    }
    QSettings().setValue("networkAdapter", missing);
    {
        const auto restored = std::make_unique<MainWindow>();
        auto* adapter = restored->findChild<QComboBox*>("networkAdapter");
        QVERIFY(adapter);
        QCOMPARE(adapter->currentData().toString(), missing);
        QVERIFY(adapter->currentText().contains("(unavailable)"));
        QVERIFY(QMetaObject::invokeMethod(restored.get(), "refreshNetworkAdapters"));
        QCOMPARE(adapter->currentData().toString(), missing);
        adapter->setCurrentIndex(0);
    }
    const auto automatic = std::make_unique<MainWindow>();
    QCOMPARE(automatic->findChild<QComboBox*>("networkAdapter")->currentIndex(), 0);
}

void MainWindowTest::inputSettings()
{
    QTemporaryDir state;
    QVERIFY(state.isValid());
    QCoreApplication::setOrganizationName("MiSTerCast-Test");
    QCoreApplication::setApplicationName("MainWindowTest");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, state.path());
    QSettings settings;
    settings.setValue("systemGamepads", true);
    settings.setValue("gamepadSlots", 2);
    {
        auto window = std::make_unique<MainWindow>();
        auto* gamepad = window->findChild<QCheckBox*>("systemGamepads");
        auto* keyboard = window->findChild<QCheckBox*>("forwardKeyboard");
        auto* mouse = window->findChild<QCheckBox*>("forwardMouse");
        auto* sensitivity = window->findChild<QSpinBox*>("mouseSensitivity");
        QVERIFY(gamepad && keyboard && mouse && sensitivity);
        QVERIFY(gamepad->isChecked() && !keyboard->isChecked() && !mouse->isChecked());
        QCOMPARE(sensitivity->value(), 100);
        keyboard->setChecked(true);
        mouse->setChecked(true);
        QVERIFY(gamepad->isChecked());
        sensitivity->setValue(155);
    }
    auto restored = std::make_unique<MainWindow>();
    QVERIFY(restored->findChild<QCheckBox*>("forwardKeyboard")->isChecked());
    QVERIFY(restored->findChild<QCheckBox*>("forwardMouse")->isChecked());
    QCOMPARE(restored->findChild<QSpinBox*>("mouseSensitivity")->value(), 155);
    QCOMPARE(QSettings().value("gamepadSlots").toInt(), 2);
}

QTEST_MAIN(MainWindowTest)
#include "MainWindowTest.moc"
