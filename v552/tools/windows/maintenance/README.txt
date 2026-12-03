Close the game, then run Verify Repair.cmd here.

Verify / Repair checks the shader cache with the bundled SPIR-V validator,
preserves damaged entries under recompdata\cache\shader-repair, and rebuilds
missing or damaged shaders found in your game and installed DLC assets.
It never starts gameplay. Cancel stops the operation; a later attempt can resume.

Normal Play uses a quick completion-record check. It does not scan thousands
of shader files. The renderer still checks shaders when they are loaded.
Use Verify / Repair after manual game-file edits or suspected cache damage.
