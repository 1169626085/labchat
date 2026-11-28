#include <coroutine>
#include <iostream>
#include <chrono>
#include <thread>
#include <string>

struct SleepAwaiter{
    std::chrono::milliseconds duration;
    bool await_ready() const noexcept{return false;}
    void await_suspend(std::coroutine_handle<> h) const noexcept{
        std::this_thread::sleep_for(duration);
    }
    void await_resume() const noexcept{}

};

// 一个极简的生成器
struct Generator {
    struct promise_type {
        int yielded_damage=0; //存放co_yield播报的中间伤害
        int final_damage=0; //存放 co_return返回的最终结果


        Generator get_return_object() {
            return Generator{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        // 协程启动后立即暂停，等待外部调用 resume
        std::suspend_always initial_suspend() { return {}; }
        // 协程结束后暂停，以便外部还能安全地获取最后一次的值（或清理）
        std::suspend_always final_suspend() noexcept { return {}; }
        void return_value(int total_dmg) {
            final_damage=total_dmg;
        }

        void return_value(const std::string& val){

        }
        void unhandled_exception() { std::terminate(); }


        bool produced_damage=false;
        // co_yield 的底层调用点
        std::suspend_always yield_value(int value) {
            yielded_damage = value;
            produced_damage=true;
            return {}; // 暂停，把控制权交还给调用方
        }
    };

    std::coroutine_handle<promise_type> handle;

    explicit Generator(std::coroutine_handle<promise_type> h) : handle(h) {}
    ~Generator() { if (handle) handle.destroy(); }

    // 恢复协程，直到它产出下一个值或结束
    bool next() {
        if (!handle || handle.done()) return false;
        handle.promise().produced_damage=false;

        handle.resume();
        return !handle.done();
    }
    bool has_new_damage() const {
    return handle && handle.promise().produced_damage;
}

    int get_current_damage() const { return handle.promise().yielded_damage;}
    int get_final_damage() const { return handle.promise().final_damage; }
};
int monster_hp=2000;
Generator npc_1(int& hp) {
    int total_dmg=0;
    while(hp >0){
        int dmg = 400;
        hp-=dmg;
        total_dmg+=dmg;
        co_yield dmg;

        co_await SleepAwaiter{std::chrono::milliseconds(500)};
    }

    co_return total_dmg;
}



int main() {
    auto gen1 = npc_1(monster_hp);
     // 循环驱动：每次 next() 会跑到 co_yield 处挂起返回
    while (gen1.next()) {
        if (!gen1.has_new_damage()) {
            continue;  // 本次停在 co_await，没有新伤害
        }

        // 只要协程没结束，就读取 co_yield 出来的伤害播报
        std::cout << "[NPC1] 攻击了怪物！造成伤害: " << gen1.get_current_damage() 
                  << " | 怪物剩余血量: " << monster_hp << "\n";
    }

    // 当 next() 返回 false 时，说明遇到了 co_return
    std::cout << "[NPC1] 战斗结束。本轮共造成伤害 (co_return): " << gen1.get_final_damage() << "\n";
    
    return 0;
}


// #include <chrono>
// #include <iostream>
// #include <thread>

// class Generator{
// public:
//     explicit Generator(int& hp):hp_(hp){}

//     bool next(){
//         while(true){
//             switch(state_){
//             case State::Attack:{
//                 if(hp_<=0){
//                     final_damage_=total_damage_;
//                     state_=State::Finished;
//                     return false;
//                 }
//                 const int dmg=400;
//                 hp_=hp_-dmg;
//                 total_damage_ += dmg;
//                 yield_damage_ =dmg;

//                 state_ = State::Wait;

//                 return true;
//             }

//             case State::Wait: {
//                 std::this_thread::sleep_for(std::chrono::milliseconds(500));
//                 state_=State::Attack;
//                 break;
//             }

//             case State::Finished:
//                 return false;


//             }
//         }
//     }

//     int get_current_damage() const {
//         return yielded_damage_;
//     }

//     int get_final_damage() const {
//         return final_damage_;
//     }
// private:
//     enum class State{
//         Attack,
//         Wait,
//         Finished
//     };

//     State state_=State::Attack;

//     int& hp_;
//     int total_damage_=0;
//     int yield_damage_=0;
//     int final_damage_=0;

// };


