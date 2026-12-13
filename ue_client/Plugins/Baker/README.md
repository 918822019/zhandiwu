# BfBaker — UE 5.8.4 Editor commandlet

An Editor-only plugin using the exact standalone sources in `tools/baker/` via the `BfBakerShared.cpp` translation unit. Enable BfBaker in the UE project and build its Editor target with a UE 5.8.4 SDK. Keep this repository layout; the Build.cs relative include path intentionally resolves to the shared C++20 library.

## Authoring

- Export only collision-bearing static mesh components. Ordinary and instanced static mesh components are supported; use `BfSkip` on an actor or component to exclude it. All world transforms, including mirrored scale, are applied.
- Each exported static mesh LOD0 must be an authored closed convex piece with 4–32 distinct vertices after welding. SMAP v1 does not support arbitrary nonconvex triangle soup; author a decomposition into convex components rather than silently convexifying a doorway. This commandlet rejects open, inward, nonconvex and oversized shapes. Use an ordinary loaded map (for World Partition, load the desired actors into the editor world before export).
- Put `BfBuilding=<name>` and optionally `BfGroundCm=<foundation Z in UE centimetres>` on a component or owner actor. Every tagged component/instance is one pre-cut building block. All members must agree on ground height. Component path, instance index, and group name are sorted to give reproducible piece bit indices. At most 16 buildings and 64 pieces per building.
- Use marker actors with `BfFlag=A`, `BfFlag=B`, `BfFlag=C` (optional `BfRadiusCm=600`), and `BfSpawn=0` or `BfSpawn=1` for capture/spawn metadata. Marker actors themselves do not become collision; their bounds define spawn half extents, with a fallback for empty marker actors.
- Supply seven non-additive `UAnimSequence` assets in order with a floor-level root and Manny-compatible bone names: head, neck_01, pelvis, upperarm_l/r, lowerarm_l/r, hand_l/r, thigh_l/r, calf_l/r, foot_l/r. Source local bone tracks are sampled at times `i/60`, composed parent-to-child, then inverse-root transformed. Unanimated bones retain reference transforms. Each segment and fixed centimetre radius passes the same cylinder and dimensional checks as the standalone baker. Trim each clip to <=1 second (60 samples), and author in-place poses within Core's allowed body envelope.

## Invocation

Use your own map/animation asset object paths. Example (PowerShell):

```powershell
& 'E:\UE_5.8\Engine\Binaries\Win64\UnrealEditor-Cmd.exe' 'E:\code\phase1_jolt_character_core\ue_client\BfClient.uproject' -run=BfSimBaker -unattended -nop4 -nullrhi -Map=/Game/Maps/AuthorMap -Out=E:/code/phase1_jolt_character_core/cooked_sim_data/ue_export -AnimStand=/Game/Anims/Stand.Stand -AnimRun=/Game/Anims/Run.Run -AnimCrouch=/Game/Anims/Crouch.Crouch -AnimCrouchRun=/Game/Anims/CrouchRun.CrouchRun -AnimSlide=/Game/Anims/Slide.Slide -AnimVault=/Game/Anims/Vault.Vault -AnimAir=/Game/Anims/Air.Air
python tools/baker/validate_cooked_assets.py cooked_sim_data/ue_export
```

Exports: `scene.simmap`, `scene.json` (flag/spawn metadata and geometry winding audit), `tactical.simanim` (seven slots), and `tactical_legacy.simanim` (five-slot Core v1 compatibility). A parse, geometry, support or animation failure returns 1 and logs the reason; a successful export returns 0.

The Editor module reads source mesh descriptions and raw animation poses through `FAnimExtractContext`. Running an asset bake requires an authored map and input animation assets. The default Play session uses the existing cooked data.
