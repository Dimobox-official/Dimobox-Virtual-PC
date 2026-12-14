#pragma once

#include <atomic>
#include <functional>


// выборки считаются, только пока true (можно включать на нужном участке работы)
inline std::atomic<bool> profileGate{ true };


// выполнить work в отдельном потоке и напечатать самые «горячие» функции (для разработки)
void ProfileRun(const std::function<void()>& work, int top = 25);
