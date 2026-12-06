// The NewLink headset app's immersive activity: the SteamVR stream. Its own class only so that the manifest can
// declare it as a VR activity next to the app's floating window (android.app.NativeActivity); both run the same
// native code (libnewlink.so, main.cpp), which tells them apart by this class name.
// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.imryuma.newlink;

public class StreamActivity extends android.app.NativeActivity {
}
