#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <audiomediatype.h>
#include <audioenginebaseapo.h>
#include <ks.h>
#include <ksmedia.h>
namespace wpf {
inline constexpr CLSID effectClass{
    0x7c8a4b31, 0x9f1e, 0x4d62, {0xa5, 0x3b, 0x1d, 0x8e, 0x4f, 0x7c, 0x2b, 0x90}};
}
