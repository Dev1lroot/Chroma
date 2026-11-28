#pragma once
// Smallest useful plugin: one menu action that reads from the host.

#include "pluginapi.h"

#include <QObject>

class HelloPlugin : public QObject, public Chroma::Plugin
{
    Q_OBJECT
    Q_PLUGIN_METADATA(IID ChromaPlugin_iid FILE "hello.json")
    Q_INTERFACES(Chroma::Plugin)
public:
    QString name() const override { return "Hello"; }
    QString version() const override { return "1.0"; }
    QString description() const override { return "Minimal example plugin: a Help menu entry that shows document info."; }
    void initialize(Chroma::Host *host) override;
};
