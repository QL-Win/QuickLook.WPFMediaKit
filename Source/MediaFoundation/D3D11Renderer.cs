using System;
using System.Runtime.InteropServices;
using DirectShowLib;
using WPFMediaKit.DirectShow.MediaPlayers;

namespace WPFMediaKit.MediaFoundation
{
    [ComImport, Guid("80319B4C-D8B4-4306-874B-CDA1E945BE34"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    internal interface ID3D11RendererSettings
    {
        [PreserveSig]
        int Configure(IEVRPresenterCallback callback, int count,
            [In, MarshalAs(UnmanagedType.LPArray, SizeParamIndex = 1)] ushort[] matrix);
    }

    [ComVisible(true)]
    internal sealed class D3D11Renderer : ICustomAllocator, IEVRPresenterCallback
    {
        private static readonly Guid RendererId = new Guid("24C65351-3DE9-4A8E-A904-670AC61CE88E");
        private IBaseFilter filter;
        private IntPtr lastSurface;

        internal D3D11Renderer(IGraphBuilder graph, ushort[] matrix)
        {
            filter = COMUtil.CreateFromDll<IBaseFilter>(EvrPresenter.GetPresenterDllPath(), RendererId);
            try
            {
                DsError.ThrowExceptionForHR(graph.AddFilter(filter, "Renderer: Direct3D11"));
                DsError.ThrowExceptionForHR(((ID3D11RendererSettings)filter).Configure(this, matrix?.Length ?? 0, matrix));
            }
            catch
            {
                COMUtil.TryFinalRelease(ref filter);
                throw;
            }
        }

        internal IBaseFilter Filter => filter;

        internal static bool IsConnected(IBaseFilter renderer)
        {
            var pin = DsFindPin.ByDirection(renderer, PinDirection.Input, 0);
            if (pin == null)
                return false;

            try
            {
                if (pin.ConnectedTo(out var decoder) < 0 || decoder == null)
                    return false;
                Marshal.ReleaseComObject(decoder);
                return true;
            }
            finally
            {
                Marshal.ReleaseComObject(pin);
            }
        }

        public event Action NewAllocatorFrame;
        public event NewAllocatorSurfaceDelegate NewAllocatorSurface;

        public int PresentSurfaceCB(IntPtr surface)
        {
            if (surface != lastSurface)
            {
                lastSurface = surface;
                NewAllocatorSurface?.Invoke(this, surface);
            }

            NewAllocatorFrame?.Invoke();
            return 0;
        }

        public void Dispose()
        {
            if (filter == null)
                return;

            ((ID3D11RendererSettings)filter).Configure(null, 0, null);
            COMUtil.TryFinalRelease(ref filter);
        }
    }
}
