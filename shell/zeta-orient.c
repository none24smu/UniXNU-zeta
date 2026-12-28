/* zeta-orient N [ROUNDS [DEGREES]]: also reports the hinge (page 0x20 usage 0xe4, hinge angle events) as open flat, 180 degrees, until this
 * phone's own hinge sensor has a driver. An iPhone Duo without a hinge angle counts as closed and shows everything on its outer screen.
 * Also tells iOS which way the phone is held (UIDeviceOrientation: 1 upright, 3 and 4 opened wide), the way an iPhone's
 * always-on processor does: a HID service of page 0x20 usage 0x8a whose events carry the orientation. After the sibling port's
 * hid_orientation.h. For as long as there is no motion sensor driver.
 * Without ROUNDS (the job that iOS starts) the phone lies flat with the screens up, 5: iOS then keeps the way it opens, and does not take
 * a charging phone for one that stands on a table, which it turns into a StandBy clock as soon as it locks. */
#include <stdint.h>
typedef const void *T; typedef long I;
extern void *dlopen(const char*,int),*dlsym(void*,const char*); extern int printf(const char*,...),atoi(const char*);
extern unsigned sleep(unsigned); extern void exit(int) __attribute__((noreturn)); extern uint64_t mach_absolute_time(void); extern void *dispatch_queue_create(const char*,void*);
static void *h; static int opened;
#define F(r,n,a) r(*n)a=(r(*)a)dlsym(h,#n); if(!n){printf("no " #n "\n");return 1;}
static T props; static T(*get)(T,T); static T(*hold)(T);
static T p_copy(void*t,void*c,T s,T k){T v=get(props,k); return v?hold(v):0;}
static unsigned char p_set(void*t,void*c,T s,T k,T v){opened++; return 1;}
static void p_note(void*t,void*c,T s,uint32_t k,T p){printf("orientation service notification %u\n",k);}
struct cb{uint64_t version;void*note,*set,*copy,*event,*output,*matching;}; static struct cb callbacks;
/* the hinge: angle, mechanical angle, speed, and state 2 (known, not closed; 1 is closed) */
static struct cb callbacks2; static T props2; static double angle; static T(*make_hinge)(T,uint64_t,uint32_t,double,double,double); static void(*set_phase)(T,uint8_t); static void(*set_integer)(T,uint32_t,I); static T(*last)(void);
/* CoreMotion takes the progress of the fold (0 closed, 1 open) from a child event, CMAnglePrivateData: vendor page 0xff0c usage 0x80, 21 bytes, a float at
 * 16. Without it the progress is 0, and SpringBoard drops an angle that is not 0 with a progress of 0: the hinge stayed closed and iOS switched this screen
 * off. The other 17 bytes reach no property of CMAngle; they are left 0. */
static T(*make_child)(T,uint64_t,uint32_t,uint32_t,uint32_t,const uint8_t*,I,uint32_t); static void(*append)(T,T,uint32_t); static void(*drop)(T);
static T hinge_event(void){uint64_t now=mach_absolute_time(); T e=make_hinge(0,now,0,angle,angle,0); if(!e)return e;
    set_integer(e,0x2c0004,angle>0?2:1); set_phase(e,4); union{float f;uint8_t b[4];}open={(float)(angle/180)}; uint8_t r[21]={0}; for(int i=0;i<4;i++)r[16+i]=open.b[i];
    T child=make_child(0,now,0xff0c,0x80,0,r,21,0); if(child){append(e,child,0); drop(child);} return e;}
static T p_copy2(void*t,void*c,T s,T k){T v=get(props2,k); return v?hold(v):0;}
static T p_event2(void*t,void*c,T s,uint32_t type,T matching,uint32_t options){static int n; if(n++<4)printf("hinge asked for event %u\n",type); return type==44?hinge_event():0;}
/* the pose (vendor page 0xff0c usage 0x1d, what CoreMotion's CMMagicPoseManager reads): report type 2, orientation of the device and of both screens,
 * hinge 3 (open flat) or 1 (closed), pose 10 (open flat, portrait) or 0, 2 = stable */
static struct cb callbacks3; static T props3; static int position; static T(*make_vendor)(T,uint64_t,uint32_t,uint32_t,uint32_t,const uint8_t*,I,uint32_t);
static T pose_event(void){uint8_t r[8]={2,position,position,position,angle>0?3:1,angle>0&&position==1?10:0,2,0}; return make_vendor(0,mach_absolute_time(),0xff0c,0x1d,0,r,8,0);}
static T p_copy3(void*t,void*c,T s,T k){T v=get(props3,k); return v?hold(v):0;}
static T p_event3(void*t,void*c,T s,uint32_t type,T matching,uint32_t options){static int n; if(n++<4)printf("pose asked for event %u\n",type); return type==1?pose_event():0;}
/* These services live inside backboardd and end with it. Without the hinge iOS takes the phone for closed and lights only its outer screen, so
 * when the event system starts anew this program ends, and launchd starts it again (KeepAlive) with new services. */
static void restarted(void*target,void*context){printf("the event system started anew\n"); exit(1);}
int main(int argc,char**argv){
    int want=argc>1?atoi(argv[1]):0,round=0; if(argc==2&&want==1)want=5; uint64_t stamp=0;
    h=dlopen("/System/Library/PrivateFrameworks/BackBoardServices.framework/BackBoardServices",2); F(int,BKHIDServicesGetCurrentDeviceOrientation,(void))
    printf("orientation is %d\n",BKHIDServicesGetCurrentDeviceOrientation()); if(want<1||want>6)return 0;
    h=dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation",2);
    F(T,CFStringCreateWithCString,(T,const char*,uint32_t)) F(T,CFNumberCreate,(T,I,const void*)) F(T,CFDictionaryCreateMutable,(T,I,const void*,const void*))
    F(void,CFDictionarySetValue,(T,T,T)) F(T,CFArrayCreate,(T,T*,I,const void*)) F(void,CFRelease,(T)) F(unsigned char,CFNumberGetValue,(T,I,void*))
    get=(T(*)(T,T))dlsym(h,"CFDictionaryGetValue"); hold=(T(*)(T))dlsym(h,"CFRetain");
    const void*kd=dlsym(h,"kCFTypeDictionaryKeyCallBacks"),*vd=dlsym(h,"kCFTypeDictionaryValueCallBacks"),*ac=dlsym(h,"kCFTypeArrayCallBacks"); T yes=*(T*)dlsym(h,"kCFBooleanTrue");
#define S(x) CFStringCreateWithCString(0,x,0x08000100)
    T d=CFDictionaryCreateMutable(0,0,kd,vd),pair=CFDictionaryCreateMutable(0,0,kd,vd);
#define N(o,k,v) {int32_t _v=v; CFDictionarySetValue(o,S(k),CFNumberCreate(0,3,&_v));}
    N(d,"PrimaryUsagePage",0x20) N(d,"PrimaryUsage",0x8a) N(d,"DeviceUsagePage",0x20) N(d,"DeviceUsage",0x8a) N(d,"VendorID",0) N(d,"ProductID",0) N(d,"ReportInterval",100000)
    N(pair,"DeviceUsagePage",0x20) N(pair,"DeviceUsage",0x8a) CFDictionarySetValue(d,S("DeviceUsagePairs"),CFArrayCreate(0,&pair,1,ac));
    CFDictionarySetValue(d,S("Built-In"),yes); CFDictionarySetValue(d,S("Transport"),S("SPU")); CFDictionarySetValue(d,S("Product"),S("Duo 2 orientation")); props=d;
    h=dlopen("/System/Library/Frameworks/IOKit.framework/IOKit",2);
    F(T,IOHIDEventSystemClientCreateWithType,(T,int,T)) F(void,IOHIDEventSystemClientScheduleWithDispatchQueue,(T,void*)) F(T,IOHIDVirtualServiceClientCreateWithCallbacks,(T,T,const void*,void*,void*))
    F(unsigned char,IOHIDVirtualServiceClientDispatchEvent,(T,T)) F(T,IOHIDEventCreateDeviceOrientationEventWithUsage,(T,uint64_t,uint32_t,uint32_t)) F(T,IOHIDEventCreateVendorDefinedEvent,(T,uint64_t,uint32_t,uint32_t,uint32_t,const uint8_t*,I,uint32_t))
    F(void,IOHIDEventSetIntegerValue,(T,uint32_t,I)) F(void,IOHIDEventAppendEvent,(T,T,uint32_t)) F(T,IOHIDServiceClientGetRegistryID,(T)) F(void,IOHIDEventSetSenderID,(T,uint64_t))
    T client=IOHIDEventSystemClientCreateWithType(0,3,0); if(!client){printf("no event system\n");return 1;}
    F(void,IOHIDEventSystemClientRegisterResetCallback,(T,void(*)(void*,void*),void*,void*)) IOHIDEventSystemClientRegisterResetCallback(client,restarted,0,0);
    IOHIDEventSystemClientScheduleWithDispatchQueue(client,dispatch_queue_create("zeta.orientation",0));
    callbacks.version=2; callbacks.note=(void*)p_note; callbacks.set=(void*)p_set; callbacks.copy=(void*)p_copy;
    T service=IOHIDVirtualServiceClientCreateWithCallbacks(client,d,&callbacks,0,0); printf("orientation service %p\n",service); if(!service)return 1;
    T d2=CFDictionaryCreateMutable(0,0,kd,vd),pair2=CFDictionaryCreateMutable(0,0,kd,vd); double degrees=argc>3?atoi(argv[3]):180;
    N(d2,"PrimaryUsagePage",0x20) N(d2,"PrimaryUsage",0xe4) N(d2,"DeviceUsagePage",0x20) N(d2,"DeviceUsage",0xe4) N(d2,"VendorID",0) N(d2,"ProductID",0) N(d2,"ReportInterval",100000)
    N(pair2,"DeviceUsagePage",0x20) N(pair2,"DeviceUsage",0xe4) CFDictionarySetValue(d2,S("DeviceUsagePairs"),CFArrayCreate(0,&pair2,1,ac));
    CFDictionarySetValue(d2,S("Built-In"),yes); CFDictionarySetValue(d2,S("Transport"),S("SPU")); CFDictionarySetValue(d2,S("Product"),S("Duo 2 hinge"));
    F(T,IOHIDEventCreateHingeAngleEvent,(T,uint64_t,uint32_t,double,double,double)) F(void,IOHIDEventSetPhase,(T,uint8_t))
    make_child=(T(*)(T,uint64_t,uint32_t,uint32_t,uint32_t,const uint8_t*,I,uint32_t))IOHIDEventCreateVendorDefinedEvent; append=(void(*)(T,T,uint32_t))IOHIDEventAppendEvent; drop=(void(*)(T))CFRelease;
    last=hinge_event; make_hinge=(T(*)(T,uint64_t,uint32_t,double,double,double))IOHIDEventCreateHingeAngleEvent; set_phase=IOHIDEventSetPhase; set_integer=IOHIDEventSetIntegerValue; angle=degrees;
    callbacks2.version=2; callbacks2.note=(void*)p_note; callbacks2.set=(void*)p_set; callbacks2.copy=(void*)p_copy2; callbacks2.event=(void*)p_event2; props2=d2;
    T hinge=IOHIDVirtualServiceClientCreateWithCallbacks(client,d2,&callbacks2,0,0); printf("hinge service %p\n",hinge); if(!hinge)return 1;
    T d3=CFDictionaryCreateMutable(0,0,kd,vd),pair3=CFDictionaryCreateMutable(0,0,kd,vd);
    N(d3,"PrimaryUsagePage",0xff0c) N(d3,"PrimaryUsage",0x1d) N(d3,"DeviceUsagePage",0xff0c) N(d3,"DeviceUsage",0x1d) N(d3,"VendorID",0) N(d3,"ProductID",0) N(d3,"ReportInterval",100000)
    N(pair3,"DeviceUsagePage",0xff0c) N(pair3,"DeviceUsage",0x1d) CFDictionarySetValue(d3,S("DeviceUsagePairs"),CFArrayCreate(0,&pair3,1,ac));
    CFDictionarySetValue(d3,S("Built-In"),yes); CFDictionarySetValue(d3,S("Transport"),S("SPU")); CFDictionarySetValue(d3,S("Product"),S("Duo 2 pose"));
    make_vendor=IOHIDEventCreateVendorDefinedEvent; position=want; props3=d3; callbacks3.version=2; callbacks3.note=(void*)p_note; callbacks3.set=(void*)p_set; callbacks3.copy=(void*)p_copy3; callbacks3.event=(void*)p_event3;
    T pose=IOHIDVirtualServiceClientCreateWithCallbacks(client,d3,&callbacks3,0,0); printf("pose service %p\n",pose); if(!pose)return 1;
    for(;;round++){
        uint64_t now=mach_absolute_time(),id=0; stamp=now>stamp?now:stamp+1; T number=IOHIDServiceClientGetRegistryID(service); if(number)CFNumberGetValue(number,4,&id);
        T event=IOHIDEventCreateDeviceOrientationEventWithUsage(0,stamp,0x64+want,0),child=IOHIDEventCreateVendorDefinedEvent(0,stamp,0xff15,2,0,(const uint8_t*)&stamp,8,0); if(!event||!child){printf("no event\n");return 1;}
        IOHIDEventSetIntegerValue(event,4,1); IOHIDEventAppendEvent(event,child,0); CFRelease(child);
        if(id)IOHIDEventSetSenderID(event,id); int ok=IOHIDVirtualServiceClientDispatchEvent(service,event); CFRelease(event);
        if(round<4) printf("sent %d ok %d sender %#llx opened %d, iOS says %d\n",want,ok,(unsigned long long)id,opened,BKHIDServicesGetCurrentDeviceOrientation());
        T he=hinge_event(); if(he){T hn=IOHIDServiceClientGetRegistryID(hinge); id=0; if(hn)CFNumberGetValue(hn,4,&id); if(id)IOHIDEventSetSenderID(he,id); ok=IOHIDVirtualServiceClientDispatchEvent(hinge,he); CFRelease(he); if(round<4)printf("hinge %d degrees ok %d sender %#llx\n",(int)angle,ok,(unsigned long long)id);}
        T pe=pose_event(); if(pe){T pn=IOHIDServiceClientGetRegistryID(pose); id=0; if(pn)CFNumberGetValue(pn,4,&id); if(id)IOHIDEventSetSenderID(pe,id); ok=IOHIDVirtualServiceClientDispatchEvent(pose,pe); CFRelease(pe); if(round<4)printf("pose ok %d sender %#llx\n",ok,(unsigned long long)id);}
        if(argc>2&&atoi(argv[2])>0&&round+1>=atoi(argv[2]))return 0;
        sleep(round<4?2:10);
    }
}
