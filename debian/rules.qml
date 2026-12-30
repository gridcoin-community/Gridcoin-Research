# The QML front end's part of debian/rules, read when DEB_BUILD_OPTIONS holds qml.

CMAKE_QML_FLAGS = -DENABLE_QML=ON

# The QML modules the program loads at run time. dpkg-shlibdeps does not see
# them. The same list as install_dependencies.sh, less the test module.
QML_RUNTIME_DEPENDS = qml6-module-qtqml, \
	qml6-module-qtqml-models, \
	qml6-module-qtqml-workerscript, \
	qml6-module-qtquick, \
	qml6-module-qtquick-controls, \
	qml6-module-qtquick-layouts, \
	qml6-module-qtquick-shapes, \
	qml6-module-qtquick-templates, \
	qml6-module-qtquick-window, \
	qml6-module-qt-labs-platform, \
	qml6-module-qt5compat-graphicaleffects, \
	libqt6shadertools6

execute_after_dh_install: install-qml
.PHONY: install-qml
install-qml:
	dh_install -pgridcoinresearch-qt usr/bin/gridcoinresearch-qml usr/bin
