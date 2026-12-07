# omwocc: software occlusion culling for OpenMW

Same idea as MSOC for MWSE: big opaque meshes are drawn into a small CPU depth
mask each frame (Intel Masked Occlusion Culling), and anything fully hidden
behind them is skipped before it reaches the GPU.

Built for one exact OpenMW build: 0.52.0, commit 73765c58 (Path of the
Incarnate's `.OpenMW` folder). Other builds may use different OSG DLLs and can crash.

## Install
Copy `omwocc.dll`, `omwocc-launcher.exe` and `omwocc.ini` into the folder that
holds `openmw.exe`. In MO2, add `omwocc-launcher.exe` as an executable with the
same arguments and start-in folder as the existing OpenMW entry, and launch the
game through it. Remove the three files to uninstall.

## Check it works
`omwocc.log` next to `openmw.exe` says whether the hooks installed and prints
per-frame stats every 10 s. Insert toggles culling (set in `omwocc.ini`).

## How it works
`omwocc-launcher.exe` starts `openmw.exe` suspended and loads `omwocc.dll`
through an APC before OpenMW's `main()` runs. The DLL hooks four exported
`osgUtil::CullVisitor::apply` overloads in `osgUtil.dll` (MinHook). Only the
camera OpenMW names `SceneCam` is affected.

Licences: Intel MOC (Apache 2.0), MinHook (BSD 2-clause).
