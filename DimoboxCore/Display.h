#pragma once


class SDLWindow;
class VGA;


// Рисует текстовый буфер VGA в SDL-окне.

class Display
{

private:

    SDLWindow& window;


public:

    explicit Display(
        SDLWindow& target
    );


    void Draw(
        VGA& vga
    );

};
