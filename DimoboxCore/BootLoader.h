#pragma once


class Bus;


class BootLoader
{
public:

    BootLoader();


    bool LoadOS(
        Bus& bus
    );
};