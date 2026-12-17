#include "main_window.hpp"

#include <QApplication>
#include <QStringList>
#include <iostream>

int main(int argc, char* argv[]) {
    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("pvui_qt_demo"));

    MainWindow win;
    const QStringList args = app.arguments();
    if (args.contains(QStringLiteral("--self-test"))) {
        bool ok = win.runSelfTest();
        std::cout << "pvui_qt_demo --self-test: " << (ok ? "PASSED" : "FAILED") << std::endl;
        return ok ? 0 : 1;
    }

    win.show();
    return app.exec();
}
