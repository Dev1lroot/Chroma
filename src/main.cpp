#include "mainwindow.h"
#include "document.h"
#include "icons.h"
#include "log.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QTimer>
#include <QSettings>
#include <QIcon>
#include <QDesktopServices>
#include <QMessageBox>
#include <QPushButton>
#include <QUrl>

int main(int argc, char *argv[])
{
    QApplication::setApplicationName("Chroma");
    QApplication::setOrganizationName("Dev1lroot Software");
    QApplication::setApplicationVersion("1.1");
    Log::start();   // (before the QApplication: what Qt says while starting is in the log too)
    QApplication app(argc, argv);
    QApplication::setDesktopFileName("chroma");
    QApplication::setWindowIcon(QIcon(":/chroma.png"));        // embedded via data/chroma.qrc

    // carry settings over from the PixelForge days (recent files, window layout, tool options)
    {
        QSettings now("Dev1lroot Software", "Chroma");
        QSettings old("PixelForge", "PixelForge");
        if (now.allKeys().isEmpty() && !old.allKeys().isEmpty()) {
            for (const QString &k : old.allKeys())
                now.setValue(k, old.value(k));
            now.sync();
        }
    }

    QCommandLineParser parser;
    parser.setApplicationDescription("Dev1lroot Software: Chroma image editor");
    parser.addHelpOption();
    parser.addVersionOption();
    parser.addPositionalArgument("files", "Images to open", "[files...]");
    parser.process(app);

    MainWindow w;
    const QStringList files = parser.positionalArguments();
    if (files.isEmpty()) {
        auto *doc = new Document(QSize(800, 600), Qt::white);
        doc->resetHistory(QObject::tr("New Image"), Icons::get("new"));
        w.addDocument(doc);
    } else {
        for (const QString &f : files)
            w.openFile(f);
    }
    w.show();
    // developer hook: CHROMA_SCREENSHOT=/path.png grabs the window once laid out, then exits
    const QString shot = qEnvironmentVariable("CHROMA_SCREENSHOT");
    if (!shot.isEmpty())
        QTimer::singleShot(1200, &w, [&w, shot] {
            w.grab().save(shot);
            QApplication::quit();
        });
    // The run before crashed: say where its log is (not in the screenshot run)
    if (shot.isEmpty() && !Log::crashedRun().isEmpty())
        QTimer::singleShot(800, &w, [&w] {
            QMessageBox box(QMessageBox::Warning, QStringLiteral("Chroma"),
                            QObject::tr("Chroma closed unexpectedly last time. What it was doing, and where it crashed, is in its log:\n%1")
                                .arg(Log::crashedRun()),
                            QMessageBox::Ok, &w);
            QPushButton *open = box.addButton(QObject::tr("Open Log Folder"), QMessageBox::ActionRole);
            box.exec();
            if (box.clickedButton() == open)
                QDesktopServices::openUrl(QUrl::fromLocalFile(Log::folder()));
        });
    const int code = app.exec();
    Log::finish();
    return code;
}
