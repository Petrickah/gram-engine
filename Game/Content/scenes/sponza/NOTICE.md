# Crytek Sponza

The `sponza` scene is **Crytek Sponza**: the Atrium Sponza Palace in Dubrovnik, re-modelled in 2010 by **Frank Meinl at Crytek** after Marko Dabrovic's original Sponza of 2002. Gram uses the OBJ/MTL version from [Morgan McGuire's Computer Graphics Archive](https://casual-effects.com/data), where McGuire corrected small errors in Crytek's export, computed bump maps from its normal maps, put the masks into the diffuse textures' alpha and removed the floating banner.

- **Copyright:** © 2010 Frank Meinl, Crytek.
- **Licence:** [Creative Commons Attribution 3.0 (CC BY 3.0)](https://creativecommons.org/licenses/by/3.0/). **The engine's MIT licence does not cover this model.**
- **Source:** `https://casual-effects.com/g3d/data10/common/model/crytek_sponza/sponza.zip`, archive dated 2016-06-28 (78 MB; 262,267 triangles, 25 materials). Cite as: *Models downloaded from Morgan McGuire's Computer Graphics Archive https://casual-effects.com/data*.

The files aren't in this repository: `gram_download_scene` (`GramEngine/GramScenes.cmake`, called by `Game/Runtime/CMakeLists.txt`) downloads the archive at configure time into `build/downloads/sponza.zip`, checks its SHA-256 and unpacks it into `build/downloads/sponza/`. Gram scales it from centimetres to metres when it loads it (`main.cpp`'s scene list); nothing else is changed.

Images and videos made with it may be published with the credit above.
