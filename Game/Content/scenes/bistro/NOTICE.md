# Amazon Lumberyard Bistro

The `bistro-exterior` and `bistro-interior` scenes are **Amazon Lumberyard Bistro**: a Paris street and the inside of its bistro, made by Amazon Lumberyard in 2017 and released through NVIDIA's Open Research Content Archive (ORCA). Gram uses the OBJ/MTL version from [Morgan McGuire's Computer Graphics Archive](https://casual-effects.com/data), McGuire's remaster of the original FBX.

- **Copyright:** © 2017 Amazon Lumberyard.
- **Licence:** [Creative Commons Attribution 4.0 (CC BY 4.0)](https://creativecommons.org/licenses/by/4.0/). **The engine's MIT licence does not cover this model.**
- **Source:** five archives under `https://casual-effects.com/g3d/data10/research/model/bistro/`: `Exterior.zip` and `Interior.zip` (the geometry and the materials), `BuildingTextures`, `OtherTextures` and `PropTextures` (the textures). Cite as: *Amazon Lumberyard Bistro, Open Research Content Archive (ORCA), 2017, http://developer.nvidia.com/orca/amazon-lumberyard-bistro*, and *Models downloaded from Morgan McGuire's Computer Graphics Archive https://casual-effects.com/data*.

The files aren't in this repository: `gram_download_scene` (`GramEngine/GramScenes.cmake`, called by `Game/Runtime/CMakeLists.txt`) downloads the archives at configure time into `build/downloads/bistro-<folder>.zip`, checks their SHA-256 and unpacks each into `build/downloads/bistro/<folder>/`, the layout the `.mtl` files' relative texture paths expect. Gram scales it from centimetres to metres when it loads it (`main.cpp`'s scene list); nothing else is changed.

Images and videos made with it may be published with the credit above.
