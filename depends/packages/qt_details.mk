qt_details_version := 6.8.5
qt_details_download_path := https://download.qt.io/archive/qt/6.8/$(qt_details_version)/submodules
qt_details_suffix := everywhere-opensource-src-$(qt_details_version).tar.xz

qt_details_qtbase_file_name := qtbase-$(qt_details_suffix)
qt_details_qtbase_sha256_hash := fc95010e94d8b1ec342eda9281fd278d5f096cf9ad8f1a0adfba9575438b0abc

qt_details_qttranslations_file_name := qttranslations-$(qt_details_suffix)
qt_details_qttranslations_sha256_hash := e4ab0fdeaf6febef29e3a7fffeaf9236ea972b24fd727e50245d22ed2bd795e2

qt_details_qttools_file_name := qttools-$(qt_details_suffix)
qt_details_qttools_sha256_hash := e8a1d632f9e9091852244b83c7b77f7dad0e1213e4e5b8b612071ae169659aa9

qt_details_qt5compat_file_name := qt5compat-$(qt_details_suffix)
qt_details_qt5compat_sha256_hash := 111c3a13cbacfa2c663a8fa12b13f05680754b42385736aff70e4bca93d09453

qt_details_qtsvg_file_name := qtsvg-$(qt_details_suffix)
qt_details_qtsvg_sha256_hash := 8ef4841a8b81d7192d908ea344137cf66a29cc110382588d91c62508e0e15e3a

qt_details_patches_path := $(PATCHES_PATH)/qt

# The qt5 repository tags the open-source LTS releases as v<version>-lts-lgpl.
qt_details_top_download_path := https://raw.githubusercontent.com/qt/qt5/refs/tags/v$(qt_details_version)-lts-lgpl
qt_details_top_cmakelists_file_name := CMakeLists.txt
qt_details_top_cmakelists_download_file := $(qt_details_top_cmakelists_file_name)
qt_details_top_cmakelists_sha256_hash := 54e9a4e554da37792446dda4f52bc308407b01a34bcc3afbad58e4e0f71fac9b
qt_details_top_cmake_download_path := $(qt_details_top_download_path)/cmake
qt_details_top_cmake_ecmoptionaladdsubdirectory_file_name := ECMOptionalAddSubdirectory.cmake
qt_details_top_cmake_ecmoptionaladdsubdirectory_download_file := $(qt_details_top_cmake_ecmoptionaladdsubdirectory_file_name)
qt_details_top_cmake_ecmoptionaladdsubdirectory_sha256_hash := 97ee8bbfcb0a4bdcc6c1af77e467a1da0c5b386c42be2aa97d840247af5f6f70
qt_details_top_cmake_qttoplevelhelpers_file_name := QtTopLevelHelpers.cmake
qt_details_top_cmake_qttoplevelhelpers_download_file := $(qt_details_top_cmake_qttoplevelhelpers_file_name)
qt_details_top_cmake_qttoplevelhelpers_sha256_hash := e11581b2101a6836ca991817d43d49e1f6016e4e672bbc3523eaa8b3eb3b64c2
