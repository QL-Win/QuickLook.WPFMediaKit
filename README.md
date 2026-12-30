# WPF MediaKit

This is the official new home of WPF MediaKit (the former was https://wpfmediakit.codeplex.com/). A library to quickly build DirectShow media player controls in WPF. The kit comes with a video player MediaUriElement (a WPF MediaElement replacement), a VideoCaptureElement for web cams and a DVDPlayerElement that plays DVDs and supports interactive menus.

For questions and answers follow the tag `wpf-mediakit` on StackOverflow: [![StackExchange](https://img.shields.io/stackexchange/stackoverflow/t/wpf-mediakit.svg)](http://stackoverflow.com/questions/tagged/wpf-mediakit)

NuGet Package: [![NuGet](https://img.shields.io/nuget/v/QuickLook.WPFMediaKit.svg)](https://www.nuget.org/packages/QuickLook.WPFMediaKit/)

[![NuGet Package](https://github.com/QL-Win/QuickLook.WPFMediaKit/actions/workflows/nuget.yml/badge.svg?branch=master)](https://github.com/QL-Win/QuickLook.WPFMediaKit/actions/workflows/nuget.yml)

Many thanks to Jeremiah Morrill who originally created and developed this awesome control!

## Supported frameworks

The NuGet package supports WPF on .NET Framework 4.6.2, .NET 8, .NET 10, and .NET 11. To build all targets from source, use the .NET 11 SDK on Windows.

## Direct3D 11 video output

Set `VideoRenderer="Direct3D11"` on a `MediaUriElement` to use the windowless DirectShow renderer in the bundled presenter DLL. The default remains EVR. The player retries with EVR if D3D11 initialization, video connection or playback fails.

Software decoding and native LAV D3D11 decoding share the same color processing. The renderer hands WPF a full-range 8-bit BGRA surface. It tone maps PQ and HLG to SDR and does not switch the display's HDR mode. For a custom dither pattern, set `MediaUriPlayer.VideoDitherMatrix` before opening the source. Supply a row-major 32 × 32 array of ranks from 0 through 1023.

Build both native Release configurations before packing the library. The native project compiles the shaders with the Windows SDK. The regression checks in [Tests/VideoRenderer.cpp](Tests/VideoRenderer.cpp) cover metadata, sample reuse and optional GPU readback.

## Contribute
There is still a lot to do! So, please feel free to help, if you are an advanced developer! :-)
Answer issues, open PR, or become a maintainer. Open an issue, if you are willing to help maintaning this project.

## Changelog

See [CHANGELOG.md](CHANGELOG.md).
