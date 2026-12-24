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
# dh_install does not run again for this package: the renames in its .install
# file have already moved their sources. The program is moved, not copied,
# because dh_missing refuses a file left in debian/tmp. The program's name does
# not select testnet, so the menu entry's -testnet stays.
install-qml:
	install -d debian/gridcointestnet-qt/usr/bin debian/gridcointestnet-qt/usr/share/applications
	mv debian/tmp/usr/bin/gridcoinresearch-qml debian/gridcointestnet-qt/usr/bin/gridcointestnet-qml
	sed -e 's/^Exec=gridcointestnet /Exec=gridcointestnet-qml /' \
		-e 's/^StartupWMClass=.*/StartupWMClass=gridcointestnet-qml/' \
		-e 's/^Name=Gridcoin Testnet$$/Name=Gridcoin Testnet (QML)/' \
		debian/gridcointestnet.desktop \
		> debian/gridcointestnet-qt/usr/share/applications/gridcointestnet-qml.desktop
