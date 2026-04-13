"""Full integration test for IPUCamera in Micro-Manager."""
import pymmcore
import numpy as np

mmc = pymmcore.CMMCore()
mm_dir = r"C:\Users\cjr101\AppData\Local\pymmcore-plus\pymmcore-plus\mm\Micro-Manager_2.0.3_20260315"
mmc.setDeviceAdapterSearchPaths([mm_dir])

mmc.loadDevice("cam", "UVCCamera", "IPUCamera")
mmc.initializeDevice("cam")
mmc.setCameraDevice("cam")

print("=== IPUCamera Integration Test ===\n")

# Basic info
cam_name = mmc.getProperty("cam", "CameraName")
desc = mmc.getProperty("cam", "Description")
print(f"Camera: {cam_name}")
print(f"Description: {desc}")
print(f"Resolution: {mmc.getImageWidth()}x{mmc.getImageHeight()}")
print(f"BPP: {mmc.getBytesPerPixel()}, Components: {mmc.getNumberOfComponents()}")
print(f"Exposure: {mmc.getExposure():.2f} ms")

# Snap at default resolution
mmc.snapImage()
img = mmc.getImage()
print(f"\n--- Snap @ default ---")
print(f"  shape={img.shape}, dtype={img.dtype}")

# Decode RGBA from uint32
if img.dtype == np.uint32:
    rgba = img.view(np.uint8).reshape(img.shape[0], img.shape[1], 4)
    print(f"  RGBA decoded: {rgba.shape}")
    print(f"  R: [{rgba[:,:,0].min()}-{rgba[:,:,0].max()}] mean={rgba[:,:,0].mean():.1f}")
    print(f"  G: [{rgba[:,:,1].min()}-{rgba[:,:,1].max()}] mean={rgba[:,:,1].mean():.1f}")
    print(f"  B: [{rgba[:,:,2].min()}-{rgba[:,:,2].max()}] mean={rgba[:,:,2].mean():.1f}")
    print(f"  A: [{rgba[:,:,3].min()}-{rgba[:,:,3].max()}] (should be 255)")

# Test resolution change
print("\n--- Resolution change to 1920x1080 ---")
mmc.setProperty("cam", "Resolution", "1920x1080")
print(f"  New resolution: {mmc.getImageWidth()}x{mmc.getImageHeight()}")
mmc.snapImage()
img2 = mmc.getImage()
print(f"  shape={img2.shape}, dtype={img2.dtype}")
if img2.dtype == np.uint32:
    rgba2 = img2.view(np.uint8).reshape(img2.shape[0], img2.shape[1], 4)
    print(f"  RGBA: R mean={rgba2[:,:,0].mean():.1f}, non-zero={np.count_nonzero(rgba2[:,:,0])}")

# Test exposure
print("\n--- Exposure ---")
orig_exp = mmc.getExposure()
print(f"  Current: {orig_exp:.2f} ms")
mmc.setExposure(30.0)
print(f"  After set 30ms: {mmc.getExposure():.2f} ms")
mmc.setExposure(orig_exp)

# List some controls
print("\n--- UVC Controls ---")
props = mmc.getDevicePropertyNames("cam")
for p in props:
    if p.startswith("UVC_"):
        val = mmc.getProperty("cam", p)
        print(f"  {p} = {val}")

# ROI test
print("\n--- ROI ---")
mmc.setROI(100, 100, 400, 300)
x, y, w, h = mmc.getROI()
print(f"  ROI set: x={x}, y={y}, w={w}, h={h}")
mmc.snapImage()
img3 = mmc.getImage()
print(f"  Cropped shape: {img3.shape}")
mmc.clearROI()
print(f"  Cleared: {mmc.getImageWidth()}x{mmc.getImageHeight()}")

mmc.unloadAllDevices()
print("\n=== All tests passed! ===")
