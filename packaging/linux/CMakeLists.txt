# Linux controller package (design 35.1): install rules for the controller binaries and desktop integration, and a
# CPack DEB for Ubuntu/Kubuntu 26.04-class systems.
#   scripts/package-deb.sh                     # configure + build + `cpack -G DEB` in the remotewm-dev image
#   cmake --install <build> --prefix /usr      # same layout without a package
# Layout (prefix /usr):
#   bin/remotewm-core, bin/remotewm-shell, bin/remotewm (CLI)
#   libexec/remotewm/remotewm-{rdp,vnc,stream}-worker   (core finds them through ../libexec/remotewm)
#   lib/systemd/user/remotewm-core.service
#   share/applications/io.remotewm.Shell.desktop, share/metainfo/io.remotewm.Shell.metainfo.xml
#   share/icons/hicolor/{scalable,symbolic}/apps/io.remotewm.Shell*.svg
#   share/remotewm/autostart/io.remotewm.Shell.desktop  (copied to ~/.config/autostart by the first-run setup)
#   share/doc/remotewm/README.Debian
if(NOT UNIX OR APPLE)
  return()
endif()
include(GNUInstallDirs)

set(_controller_bins remotewm-core remotewm-shell remotewm)
set(_workers remotewm-rdp-worker remotewm-vnc-worker remotewm-stream-worker)
set(_missing)
foreach(t IN LISTS _controller_bins)
  if(TARGET ${t})
    install(TARGETS ${t} RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT controller)
  else()
    list(APPEND _missing ${t})
  endif()
endforeach()
foreach(t IN LISTS _workers)
  if(TARGET ${t})
    install(TARGETS ${t} RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/remotewm COMPONENT controller)
  else()
    list(APPEND _missing ${t})
  endif()
endforeach()
if(_missing)
  message(STATUS "packaging/linux: not configured, so not installed: ${_missing}")
endif()

set(_pkg ${CMAKE_CURRENT_SOURCE_DIR})
install(FILES ${_pkg}/systemd/remotewm-core.service DESTINATION lib/systemd/user COMPONENT controller)
install(FILES ${_pkg}/io.remotewm.Shell.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications COMPONENT controller)
install(FILES ${_pkg}/autostart/io.remotewm.Shell.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/remotewm/autostart
        COMPONENT controller)
install(FILES ${_pkg}/icons/io.remotewm.Shell.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps
        COMPONENT controller)
install(FILES ${_pkg}/icons/io.remotewm.Shell-symbolic.svg
        DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/symbolic/apps COMPONENT controller)
string(TIMESTAMP REMOTEWM_RELEASE_DATE "%Y-%m-%d" UTC)
configure_file(${_pkg}/metainfo/io.remotewm.Shell.metainfo.xml ${CMAKE_CURRENT_BINARY_DIR}/io.remotewm.Shell.metainfo.xml
               @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/io.remotewm.Shell.metainfo.xml DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo
        COMPONENT controller)
install(FILES ${_pkg}/debian/README.Debian ${PROJECT_SOURCE_DIR}/LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/remotewm
        COMPONENT controller)

# ---- CPack DEB ----
set(CPACK_GENERATOR "DEB")
set(CPACK_PACKAGE_NAME "remotewm")
set(CPACK_PACKAGE_VENDOR "RemoteWM contributors")
set(CPACK_PACKAGE_CONTACT "RemoteWM contributors <noreply@remotewm.invalid>")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Keyboard-first workspace for remote computers (controller)")
set(CPACK_PACKAGING_INSTALL_PREFIX "/usr")
set(CPACK_STRIP_FILES ON)
set(CPACK_DEBIAN_PACKAGE_RELEASE "${REMOTEWM_DEB_RELEASE}")
if(NOT CPACK_DEBIAN_PACKAGE_RELEASE)
  set(CPACK_DEBIAN_PACKAGE_RELEASE "1")
endif()
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_SECTION "net")
set(CPACK_DEBIAN_PACKAGE_PRIORITY "optional")
set(CPACK_DEBIAN_PACKAGE_HOMEPAGE "https://github.com/AdamFrisby/RemoteWM")
set(CPACK_DEBIAN_PACKAGE_DESCRIPTION
    "Keyboard-first workspace for remote computers (controller)\n RemoteWM shows many remote computers at once, as tiles or as remote application\n windows managed like local ones. It speaks RDP and VNC, and the RemoteWM host\n protocol for seamless windows and sign-in.\n .\n This package contains the controller: remotewm-shell (the workspace UI),\n remotewm-core (a systemd user service holding sessions and the credential\n vault), the protocol workers and the remotewm command-line tool.")
# Library dependencies come from dpkg-shlibdeps; QML modules are loaded at run time and must be listed by hand.
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_PACKAGE_DEPENDS
    "qml6-module-qtquick, qml6-module-qtquick-window, qml6-module-qtqml-models, qml6-module-qtqml-workerscript, qt6-wayland")
# A Secret Service provider keeps the vault key (KWallet's ksecretd on Plasma, GNOME Keyring elsewhere); the portal
# provides the global Leader shortcut (GlobalShortcuts) on Wayland.
set(CPACK_DEBIAN_PACKAGE_RECOMMENDS "xdg-desktop-portal, kwalletmanager | gnome-keyring, ca-certificates")
set(CPACK_DEBIAN_PACKAGE_SUGGESTS "cage")
set(CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA "${_pkg}/debian/postinst;${_pkg}/debian/prerm;${_pkg}/debian/postrm")
set(CPACK_DEBIAN_PACKAGE_CONTROL_STRICT_PERMISSION ON)
include(CPack)
