// Timestamped mouse movement becomes a coherent 200 Hz virtual motion sensor.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
namespace nx::plat {
struct MouseGyroSample {
    uint64_t delta_ns = 5000000;
    uint64_t sampling_number = 0;
    float acceleration[3] = {0, 0, -1};
    float velocity[3] = {}; // body-axis revolutions/second, as required by nn::hid
    float angle[3] = {};    // integrated body-axis revolutions
    // HID stores the transpose of the body-to-world matrix (the sensor axes).
    float direction[9] = {1,0,0, 0,1,0, 0,0,1};
};
// Caller serializes UI events and reads. Reads never consume motion: both sensors
// see identical numbered samples, including when queried repeatedly in one tick.
class MouseGyro {
    static constexpr uint64_t tick_ns = 5000000;
    static constexpr double tau = 6.2831853071795864769;
    std::array<MouseGyroSample,16> history_{};
    unsigned count_=0, head_=0;
    uint64_t tick_=0;
    bool initialized_=false, captured_=false;
    double q_[4]={0,0,0,1}; // body-to-world quaternion, xyzw
    double pending_[3]={}, angle_[3]={};

    void integrate(double* radians) {
        const double magnitude=std::hypot(radians[0],radians[1],radians[2]);
        if (magnitude==0) return;
        const double k=std::sin(magnitude*.5)/magnitude;
        const double x=radians[0]*k,y=radians[1]*k,z=radians[2]*k,w=std::cos(magnitude*.5);
        const double next[4]={q_[3]*x+q_[0]*w+q_[1]*z-q_[2]*y,
                              q_[3]*y-q_[0]*z+q_[1]*w+q_[2]*x,
                              q_[3]*z+q_[0]*y-q_[1]*x+q_[2]*w,
                              q_[3]*w-q_[0]*x-q_[1]*y-q_[2]*z};
        double norm=0;for(double v:next)norm+=v*v;norm=std::sqrt(norm);
        for(unsigned i=0;i<4;i++)q_[i]=next[i]/norm;
        for(unsigned i=0;i<3;i++)angle_[i]+=radians[i]/tau;
    }
    void publish(const double* delta) {
        MouseGyroSample s;s.sampling_number=tick_+1;
        for(unsigned i=0;i<3;i++) {
            s.angle[i]=float(angle_[i]);
            s.velocity[i]=float(delta[i]/tau*200.0);
        }
        const double x=q_[0],y=q_[1],z=q_[2],w=q_[3];
        // R(q)^T: sead's NinSixAxisSensorAddon transposes this back before
        // PlayerCtrlData200Hz integrates local body rates with q*dq.
        const float m[9]={float(1-2*(y*y+z*z)),float(2*(x*y+z*w)),float(2*(x*z-y*w)),
                          float(2*(x*y-z*w)),float(1-2*(x*x+z*z)),float(2*(y*z+x*w)),
                          float(2*(x*z+y*w)),float(2*(y*z-x*w)),float(1-2*(x*x+y*y))};
        for(unsigned i=0;i<9;i++)s.direction[i]=m[i];
        s.acceleration[0]=-m[2];s.acceleration[1]=-m[5];s.acceleration[2]=-m[8];
        if(count_)head_=(head_+1)%16;
        history_[head_]=s;count_=std::min(count_+1,16u);
    }
    void advance(uint64_t now) {
        const uint64_t target=now/tick_ns;
        const double zero[3]={};
        if(!initialized_) { initialized_=true;tick_=target;publish(zero);return; }
        if(target<=tick_)return;
        // Keep catch-up bounded after load stalls. Preserve all queued movement
        // in the orientation, but old samples outside the last 16 expire.
        if(target-tick_>16) {
            integrate(pending_);for(double& v:pending_)v=0;
            tick_=target-16;count_=0;head_=0;
        }
        while(tick_<target) {
            ++tick_;integrate(pending_);publish(pending_);
            for(double& v:pending_)v=0;
        }
    }
public:
    void capture(bool on,uint64_t now) {
        advance(now);captured_=on;
    }
    void move(int32_t dx,int32_t dy,double degrees_per_pixel,uint64_t now) {
        advance(now);
        if(!captured_ || !std::isfinite(degrees_per_pixel) || degrees_per_pixel<=0 || degrees_per_pixel>10)return;
        // Preserve established direction signs: mouse up tilts up, right turns
        // right. HID direction is inverse orientation, hence body rates have
        // opposite signs to the former independent Euler-direction scalars.
        pending_[0]+=double(dy)*degrees_per_pixel*tau/360.0;
        pending_[1]-=double(dx)*degrees_per_pixel*tau/360.0;
    }
    unsigned samples(unsigned sensor,uint64_t now,MouseGyroSample* out,unsigned capacity) {
        if(sensor>=2 || !out || capacity==0)return 0;
        advance(now);const unsigned n=std::min({capacity,count_,16u});
        for(unsigned i=0;i<n;i++)out[i]=history_[(head_+16-i)%16];
        return n;
    }
    MouseGyroSample sample(unsigned sensor,uint64_t now) {
        MouseGyroSample s;samples(sensor,now,&s,1);return s;
    }
};
bool read_mouse_gyro(unsigned sensor,MouseGyroSample& sample);
unsigned read_mouse_gyro_states(unsigned sensor,MouseGyroSample* samples,unsigned capacity);
} // namespace nx::plat
