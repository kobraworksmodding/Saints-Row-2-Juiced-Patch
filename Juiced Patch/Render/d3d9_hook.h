#pragma once

class D3D9Hook {
public:
    static void configure_dxvk(); // call before the first Direct3DCreate9
    static bool initialize();
};