// SPDX-License-Identifier: MPL-2.0
#include "usb/df/vendor/lwip/ncm_netif.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <tuple>
#include "ncm_fixture.hpp"
#include "test_framework.hpp"
#include <freertos/scheduler.hpp>
#include <freertos/thread.hpp>
#include <freertos/tick_timer.hpp>
#include <lwip/etharp.h>
#include <lwip/inet_chksum.h>
#include <lwip/netifapi.h>
#include <lwip/tcpip.h>
#include <lwip/udp.h>

// needed by the POSIX ports
extern "C" long xPortIsInsideInterrupt()
{
    return 0;
}
extern "C" unsigned int lwip_port_rand()
{
    return static_cast<unsigned int>(std::rand());
}

namespace
{
using namespace std::chrono_literals;
using freertos::thread;
using freertos::tick_timer;
namespace this_thread = freertos::this_thread;

constexpr std::chrono::milliseconds TX_TIMEOUT{CONFIG_C2USB_LWIP_NCM_NETIF_TX_TIMEOUT_MS};
constexpr size_t STACK_SIZE = 16384;
constexpr usb::cdc::mac_address DEVICE_ADDRESS{2, 0, 0, 0, 0, 2};
constexpr uint16_t PORT = 7000;

thread* worker_thread{};

struct test_netif : usb::df::lwip::ncm_netif
{
    test_netif()
        : ncm_netif(DEVICE_ADDRESS, worker_thread)
    {}
};
using ncm_fixture = test::ncm_fixture<test_netif, 512>;

// one for all test cases, as the netif stays in lwIP
ncm_fixture* f{};
udp_pcb* pcb{};
ip4_addr_t host_ip{};
unsigned rx_count{};
bool sender_done{};

class core_lock
{
  public:
    core_lock() { LOCK_TCPIP_CORE(); }
    ~core_lock() { UNLOCK_TCPIP_CORE(); }
    core_lock(const core_lock&) = delete;
    core_lock& operator=(const core_lock&) = delete;
};

template <class F>
bool wait_for(F condition, std::chrono::milliseconds timeout = 200ms)
{
    for (const auto start = tick_timer::now(); tick_timer::now() - start < timeout;)
    {
        if (condition())
        {
            return true;
        }
        this_thread::sleep_for(1ms);
    }
    return condition();
}

bool link_is_up()
{
    return netif_is_link_up(f->netif.netif_handle());
}
bool wait_for_link(bool up, std::chrono::milliseconds timeout = 200ms)
{
    return wait_for([up] { return link_is_up() == up; }, timeout);
}

/// @brief  Sends a UDP datagram, only one fits an NTB.
int send(uint8_t marker)
{
    const core_lock lock;
    auto* packet = pbuf_alloc(PBUF_TRANSPORT, 420, PBUF_RAM);
    std::memset(packet->payload, marker, packet->len);
    const auto err = udp_sendto(pcb, packet, &host_ip, PORT);
    pbuf_free(packet);
    return err;
}

/// @brief  Sends a frame that passed lwIP's link check already. Nothing else fits its NTB.
int send_frame(uint8_t marker)
{
    const core_lock lock;
    auto* packet = pbuf_alloc(PBUF_RAW, 470, PBUF_RAM);
    std::memset(packet->payload, marker, packet->len);
    auto* netif = f->netif.netif_handle();
    const auto err = netif->linkoutput(netif, packet);
    pbuf_free(packet);
    return err;
}

/// @brief  The host reads an NTB.
/// @return the last byte of its first datagram, or -1 if there's none
int host_read()
{
    while (const auto xfer = f->mac.peek(ncm_fixture::IN_EP))
    {
        int marker = -1;
        if (xfer->size() > 0) // not a ZLP
        {
            marker = test::decode_ntb({xfer->data(), xfer->size()}).value().at(0).back();
        }
        f->mac.complete(ncm_fixture::IN_EP);
        if (marker >= 0)
        {
            return marker;
        }
    }
    return -1;
}

/// @brief  The host reads until the device has nothing more to send.
void host_drain()
{
    for (int idle = 0; idle < 5; ++idle)
    {
        while (host_read() >= 0)
        {
            idle = 0;
        }
        this_thread::sleep_for(1ms);
    }
}

/// @brief  The host sends a UDP datagram to the device.
void host_send()
{
    constexpr std::array<uint8_t, 14> eth{2, 0, 0, 0, 0, 2, 2, 0, 0, 0, 0, 1, 8, 0};
    std::array<uint8_t, 60> frame{};
    std::ranges::copy(eth, frame.begin());
    ip_hdr ip{};
    IPH_VHL_SET(&ip, 4, IP_HLEN / 4);
    IPH_LEN_SET(&ip, lwip_htons(frame.size() - eth.size()));
    IPH_TTL_SET(&ip, 64);
    IPH_PROTO_SET(&ip, IP_PROTO_UDP);
    ip.src.addr = host_ip.addr;
    ip.dest.addr = netif_ip4_addr(f->netif.netif_handle())->addr;
    IPH_CHKSUM_SET(&ip, inet_chksum(&ip, IP_HLEN));
    std::memcpy(&frame[eth.size()], &ip, sizeof(ip));
    const udp_hdr udp{lwip_htons(PORT), lwip_htons(PORT),
                      lwip_htons(frame.size() - eth.size() - IP_HLEN), 0};
    std::memcpy(&frame[eth.size() + IP_HLEN], &udp, sizeof(udp));

    std::array<uint32_t, 64> buffer{};
    auto& ntb = usb::cdc::ncm::tx_ntb<16>::create(
        {c2usb::std_layout_cast<uint8_t*>(buffer.data()), sizeof(buffer)}, {sizeof(buffer), 0}, 0);
    CHECK(ntb.append_datagram(frame.begin(), frame.end()));
    const auto sealed = ntb.seal();
    std::ranges::copy(sealed, f->mac.peek(ncm_fixture::OUT_EP).value().data());
    f->mac.complete(ncm_fixture::OUT_EP, static_cast<uint16_t>(sealed.size()));
}

/// @brief  The host restarts the data interface, and the worker connects the link.
void connect()
{
    CHECK(f->set_configuration(1));
    CHECK(f->set_alt_setting(0));
    CHECK(f->set_alt_setting(1));
    CHECK(wait_for([] { return f->mac.pending_count(ncm_fixture::NOTIFY_EP) > 0; }));
    CHECK(f->complete_notification());
    CHECK(wait_for_link(true));
    host_drain();
    rx_count = 0;
}

/// @brief  Fills both NTBs with the markers 1 and 2, then sends until the link goes down.
void stall()
{
    CHECK(send(1) == int(ERR_OK));
    CHECK(send(2) == int(ERR_OK));
    CHECK(link_is_up());

    auto start = tick_timer::now();
    CHECK(send(3) == int(ERR_IF));
    CHECK((tick_timer::now() - start) >= TX_TIMEOUT);

    // sent before the worker runs: fails without waiting
    start = tick_timer::now();
    CHECK(send_frame(3) == int(ERR_IF));
    CHECK((tick_timer::now() - start) < (TX_TIMEOUT / 2));

    CHECK(wait_for_link(false));
    CHECK(send(3) == int(ERR_RTE));
    // it's only between the adapter and lwIP
    CHECK((f->func.get_state() == ncm_fixture::ncm_state::CONNECTED));
    CHECK(f->mac.pending_count(ncm_fixture::NOTIFY_EP) == size_t(0));
}

void run_worker(void*)
{
    // the worker needs the function, which its first state change provides
    this_thread::wait_signal();
    thread::notifier{}.signal(); // the flags are still set
    f->netif.worker();
}

void run_tests(void*)
{
    worker_thread = freertos::make_thread(&run_worker, nullptr, STACK_SIZE, thread::priority(2));
    static ncm_fixture fixture;
    f = &fixture;
    auto* netif = f->netif.netif_handle();

    ip4_addr_t address{};
    ip4_addr_t netmask{};
    const ip4_addr_t gateway{};
    IP4_ADDR(&address, 192, 0, 2, 1);
    IP4_ADDR(&netmask, 255, 255, 255, 0);
    IP4_ADDR(&host_ip, 192, 0, 2, 2);
    tcpip_init(nullptr, nullptr);
    netifapi_netif_add(netif, &address, &netmask, &gateway,
                       static_cast<usb::df::lwip::ncm_netif*>(&f->netif),
                       &usb::df::lwip::ncm_netif::init, &tcpip_input);
    netifapi_netif_set_default(netif);
    netifapi_netif_set_up(netif);
    {
        const core_lock lock;
        pcb = udp_new();
        udp_bind(pcb, IP4_ADDR_ANY, PORT);
        udp_recv(
            pcb,
            [](void*, udp_pcb*, pbuf* packet, const ip_addr_t*, u16_t)
            {
                ++rx_count;
                pbuf_free(packet);
            },
            nullptr);
    }
    connect();
    {
        const core_lock lock;
        eth_addr host{{2, 0, 0, 0, 0, 1}};
        etharp_add_static_entry(&host_ip, &host);
    }

    const bool failed = boost::ut::cfg<>.run({.report_errors = true});
    std::fflush(nullptr);
    // the threads don't end
    std::_Exit(failed ? EXIT_FAILURE : EXIT_SUCCESS);
}

SUITE(lwip_ncm_netif_)
{
    TEST_CASE("a send waits for the host to read")
    {
        connect();
        CHECK(send(1) == int(ERR_OK));
        CHECK(send(2) == int(ERR_OK));
        sender_done = false;
        std::ignore = freertos::make_thread(
            +[](void*)
            {
                CHECK(send(3) == int(ERR_OK));
                sender_done = true;
                thread::get_current()->suspend();
            },
            nullptr, STACK_SIZE, thread::priority(2));
        this_thread::sleep_for(TX_TIMEOUT / 2);
        CHECK(not sender_done);
        CHECK(link_is_up());
        CHECK(host_read() == 1);
        CHECK(wait_for([] { return sender_done; }));
        CHECK(link_is_up());
        CHECK(host_read() == 2);
        CHECK(host_read() == 3);
    };

    TEST_CASE("the link is down while the host doesn't read")
    {
        connect();
        stall();

        // receiving doesn't tell that the host reads
        for (unsigned count = 1; count <= 3; ++count)
        {
            host_send();
            CHECK(wait_for([count] { return rx_count == count; }));
        }
        CHECK(not link_is_up());

        CHECK(host_read() == 1);
        CHECK(wait_for_link(true));
        CHECK(host_read() == 2);
        host_drain();
        CHECK(send(4) == int(ERR_OK));
        CHECK(host_read() == 4);
    };

    // lwIP sends a gratuitous ARP from the worker, when that sets the link up
    TEST_CASE("the worker's own send times out")
    {
        connect();
        stall();
        CHECK(host_read() == 1);
        CHECK(send_frame(4) == int(ERR_OK)); // takes the space before the worker runs
        CHECK(wait_for_link(true));
        host_send();
        CHECK(wait_for_link(false, TX_TIMEOUT * 2));
        CHECK(wait_for([] { return rx_count == 1; }));

        CHECK(host_read() == 2);
        CHECK(wait_for_link(true));
        host_drain();
        CHECK(link_is_up());
    };

    TEST_CASE("the worker keeps its events while its own send waits")
    {
        connect();
        stall();
        CHECK(host_read() == 1);
        CHECK(send_frame(4) == int(ERR_OK));
        CHECK(wait_for_link(true));
        host_send();
        CHECK(host_read() == 2);
        CHECK(wait_for([] { return rx_count == 1; }));
        CHECK(link_is_up());
    };

    TEST_CASE("a reconnection ends the stall")
    {
        connect();
        stall();
        connect();
        CHECK(send(4) == int(ERR_OK));
        CHECK(host_read() == 4);
    };

    TEST_CASE("a resume ends the stall")
    {
        connect();
        stall();
        f->mac.set_power(usb::power::state::L2_SUSPEND);
        this_thread::sleep_for(10ms);
        CHECK(not link_is_up());
        f->mac.set_power(usb::power::state::L0_ON);
        CHECK(wait_for_link(true));
    };
};
} // namespace

int main()
{
    std::ignore =
        freertos::make_thread(&run_tests, nullptr, STACK_SIZE, thread::priority(1), "tests");
    freertos::scheduler::start();
}
