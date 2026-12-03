'use strict';
const test = require('node:test');
const { compile, section } = require('./host_cpp.cjs');

test('a late SDK write observes cancellation on return and retains TLS until the owner can release it', t => {
    compile(t, `
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
enum {MBEDTLS_ERR_SSL_WANT_READ=-7,MBEDTLS_ERR_SSL_WANT_WRITE=-8,MSG_DONTWAIT=0};
struct Tls{int ssl;};
struct NwConn{int sock;Tls* tls;bool aborted=false,timed_out=false;};
uint32_t now,stall;bool active,waited;
unsigned long millis(){return now;}
bool held(){return now>=1;}
int mbedtls_ssl_write(int*,const uint8_t*,size_t n){assert(active);now+=stall;assert(active);return (int)n;}
int lwip_send(int,const uint8_t*,size_t,int){return -1;}
#define pdMS_TO_TICKS(t) (t)
#define portTICK_PERIOD_MS 1
void vTaskDelay(uint32_t t){waited=true;now+=t;}
${section('net_transport.cpp','static uint32_t nw_remaining_ms','static int nw_tls_bio_send')}
${section('net_transport.cpp','bool nw_conn_write_all','int nw_conn_read_some')}
int main(){
    Tls tls{};uint8_t data=7;
    for(unsigned delay=1000;delay<=12000;delay+=11000){
        NwConn c{3,&tls};now=0;stall=delay;active=true;
        assert(!nw_conn_write_all(c,&data,1,0,8000,held));
        assert(c.aborted && now-1==delay-1 && !waited);active=false;
    }
    now=0;nw_wait_io(1000);assert(now==10);nw_wait_io(3);assert(now==13);
}`)();
});

test('only authenticated TLS closure or plain TCP EOF may delimit a response', t => {
    compile(t, `
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
enum {MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY=-9, MBEDTLS_ERR_SSL_WANT_READ=-7,MBEDTLS_ERR_SSL_WANT_WRITE=-8,MSG_DONTWAIT=0};
struct Tls{int ssl;};
struct NwConn{int sock;Tls* tls;bool eof=false;};
int result;bool budget=true;
int mbedtls_ssl_read(int*,uint8_t*,size_t){return result;}
int lwip_recv(int,uint8_t*,size_t,int){return result;}
bool nw_conn_check_budget(NwConn&,unsigned long,uint32_t,bool(*)(),uint32_t*){return budget;}
void nw_wait_io(uint32_t){assert(false);}
${section('net_transport.cpp','int nw_conn_read_some(')}
int main(){
    Tls tls{};NwConn c{3,&tls};uint8_t buf[8];
    auto read=[&](){return nw_conn_read_some(c,buf,sizeof(buf),0,100,nullptr);};
    result=0;assert(read()<0 && !c.eof);
    result=-2;assert(read()<0 && !c.eof);
    result=1;assert(read()==1 && !c.eof);
    result=MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY;assert(read()==0 && c.eof);
    c.tls=nullptr;c.eof=false;result=0;assert(read()==0 && c.eof);
}`)();
});

test('X.509 validity at both UTC boundaries, intermediate certificate, trust flags and unavailable verification result', t => {
    compile(t, `
#include <cassert>
#include <cstdint>
#include <ctime>
#include <tuple>
struct mbedtls_x509_time {int y,m,d,h,mi,s; auto fields() const{return std::tie(y,m,d,h,mi,s);}};
struct mbedtls_x509_crt {mbedtls_x509_time valid_from,valid_to;};
int mbedtls_x509_time_cmp(const mbedtls_x509_time* a,const mbedtls_x509_time* b){
    return (a->fields()>b->fields())-(a->fields()<b->fields());
}
enum {MBEDTLS_ERR_SSL_INTERNAL_ERROR=-2, MBEDTLS_ERR_X509_CERT_VERIFY_FAILED=-3,
      MBEDTLS_X509_BADCERT_FUTURE=2, MBEDTLS_X509_BADCERT_EXPIRED=4};
struct mbedtls_ssl_config {int (*f_vrfy)(void*,mbedtls_x509_crt*,int,uint32_t*);void* p_vrfy;};
#define MBEDTLS_PRIVATE(f) f
int trust(void* ctx,mbedtls_x509_crt*,int depth,uint32_t* f){
    assert(ctx && (depth==0 || depth==1));
    if(*f==16)return MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
    if(*f==8)*f=0; return 0;
}
time_t epoch=1796342400; // 2026-12-04 00:00:00 UTC
time_t stub_time(void*){return epoch;}
#define time stub_time
#ifdef _WIN32
#define gmtime_r(p,t) (gmtime_s(t,p)==0?t:nullptr)
#endif
${section('net_transport.cpp','static int nw_verify_cert','static uint32_t nw_remaining_ms')}
int main(){
    mbedtls_ssl_config conf{trust,&conf};
    mbedtls_x509_crt crt{{2026,12,4,0,0,0},{2026,12,4,0,0,1}};
    uint32_t f=8;
    assert(nw_verify_cert(&conf,&crt,0,&f)==0 && !f);
    epoch++;assert(nw_verify_cert(&conf,&crt,0,&f)==0 && !f);
    epoch++;assert(nw_verify_cert(&conf,&crt,1,&f)==0 && f==4);
    epoch-=3;f=8;assert(nw_verify_cert(&conf,&crt,0,&f)==0 && f==2);
    f=16;assert(nw_verify_cert(&conf,&crt,0,&f)==-3);
    epoch=0;f=0;assert(nw_verify_cert(&conf,&crt,0,&f)==-2);
    assert(!nw_cert_failed(-2,UINT32_MAX) && !nw_cert_failed(0,UINT32_MAX));
    assert(nw_cert_failed(-3,UINT32_MAX) && nw_cert_failed(-2,4) && !nw_cert_failed(0,0));
}`)();
});

test('DNS releases the caller while tcpip is busy, drops cancelled submissions and late answers', t => {
    const resolve = section('net_transport.cpp', 'struct NwDnsSlot', 'void nw_ensure_sysclock');
    compile(t, `
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>
#define __atomic_fetch_and(p,v,m) std::atomic_ref(*(p)).fetch_and(v)
#define __atomic_compare_exchange_n(p,e,v,w,s,f) std::atomic_ref(*(p)).compare_exchange_strong(*(e),v)
#define __atomic_load_n(p,m) std::atomic_ref(*(p)).load()
#define __atomic_store_n(p,v,m) std::atomic_ref(*(p)).store(v)
struct IPAddress { uint32_t v; IPAddress(uint32_t x=0):v(x) {} IPAddress(int,int,int,int):v(1) {} };
bool nw_parse_ipv4_strict(const char*,uint8_t*) { return false; }
using ip_addr_t=uint32_t;
#define IP_IS_V4(p) true
#define ip4_addr_get_u32(p) (*(p))
#define ip_2_ip4(p) (p)
#define pdMS_TO_TICKS(x) (x)
#define portTICK_PERIOD_MS 1
using err_t=int;
enum {ERR_OK, ERR_INPROGRESS, ERR_MEM, LWIP_DNS_ADDRTYPE_IPV4};
unsigned now, hold_at, submit_at; bool queue_full, immediate;
unsigned millis(){ return now; }
bool held(){ return now>=hold_at; }
using Job=void(*)(void*);
struct Queued {Job job; void* arg;};
std::vector<Queued> queue;
void drain(){ auto copy=queue; queue.clear(); for (auto q:copy) q.job(q.arg); }
int tcpip_try_callback(Job job,void* arg){ if(queue_full)return ERR_MEM; queue.push_back({job,arg});return ERR_OK; }
void vTaskDelay(unsigned ms){ now+=ms; if(now>=submit_at)drain(); }
using Found=void(*)(const char*,const ip_addr_t*,void*);
Found reply; void* token; unsigned registrations;
int dns_gethostbyname_addrtype(const char* host,ip_addr_t* out,Found cb,void* arg,int){
    assert(!strcmp(host,"example.test")); registrations++;
    if(immediate){*out=42;return ERR_OK;} reply=cb; token=arg;return ERR_INPROGRESS;
}
${resolve}
int main(){
    IPAddress ip; const unsigned never=UINT32_MAX;
    submit_at=never; hold_at=1;
    assert(!nw_resolve_ipv4_bounded("example.test",ip,3000,held) && now==10);
    now=12000;drain();assert(!registrations);
    now=0;hold_at=never;
    for(int i=0;i<4;i++)assert(!nw_resolve_ipv4_bounded("example.test",ip,7,held));
    assert(now==28 && queue.size()==4);
    assert(!nw_resolve_ipv4_bounded("example.test",ip,3000,held) && now==28);
    drain(); assert(!registrations);
    now=0;submit_at=0;hold_at=15;
    assert(!nw_resolve_ipv4_bounded("example.test",ip,3000,held) && now==20 && registrations==1);
    ip_addr_t late=99; reply(nullptr,&late,token);
    now=0;hold_at=never;immediate=true;
    assert(nw_resolve_ipv4_bounded("example.test",ip,30,held) && ip.v==42);
    queue_full=true; assert(!nw_resolve_ipv4_bounded("example.test",ip,30,held));
    for(auto& slot:s_dns_slots)assert(slot.owners==0);
}`)();
});
