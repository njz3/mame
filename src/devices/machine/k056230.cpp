// license:BSD-3-Clause
// copyright-holders:Fabio Priuli, Ariane Fugmann
/**************************************************************************************************

Konami IC 056230 (LANC) / KS40011

Device Notes:
-The custom IC itself
-64k shared ram
-LS161 4-bit binary counter
-PAL(056787) for racinfrc's sub board and plygonet.cpp
-PAL(056787A) for zr107.cpp, gticlub.cpp and thunderh's I/O board
-HYC2485S RS485 transceiver

TODO:
- "manual" TX/RX mode
- LANC part name for konami/viper.cpp

**************************************************************************************************/

#include "emu.h"
#include "k056230.h"

#include "emuopts.h"
#include "endianness.h"

#include "asio.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <mutex>

#define LOG_REG_READS   (1U << 1)
#define LOG_REG_WRITES  (1U << 2)
#define LOG_RAM_READS   (1U << 3)
#define LOG_RAM_WRITES  (1U << 4)
#define LOG_UNKNOWNS    (1U << 5)
#define LOG_ALL (LOG_REG_READS | LOG_REG_WRITES | LOG_RAM_READS | LOG_RAM_WRITES | LOG_UNKNOWNS)

#define VERBOSE (0)
#include "logmacro.h"

namespace {

// diagnostic trace (MAME_K056230_TRACE): at most this many mode/control lines per emulated second
constexpr unsigned TRACE_CHANGES = 10;

} // anonymous namespace

class k056230_device::context
{
public:
	context(k056230_device &device) :
		m_device(device),
		m_acceptor(m_ioctx),
		m_sock_rx(m_ioctx),
		m_sock_tx(m_ioctx),
		m_timeout_tx(m_ioctx),
		m_stopping(false),
		m_state_rx(0U),
		m_state_tx(0U),
		m_sending(false),
		m_rx_discard(UINT_MAX)
	{
		// diagnostic trace of the link, written to the file named by this environment variable
		char const *const trace_file = std::getenv("MAME_K056230_TRACE");
		if (trace_file && *trace_file)
			m_trace = std::fopen(trace_file, "a");
		m_trace_start = std::chrono::steady_clock::now();
		if (m_trace)
		{
			// the other lines count seconds from here: give the local time to match them with screenshots
			std::time_t const now = std::time(nullptr);
			char date[32];
			std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", std::localtime(&now));
			trace("trace started %s local time\n", date);
		}
	}

	~context()
	{
		if (m_trace)
			std::fclose(m_trace);
	}

	bool tracing() const { return m_trace != nullptr; }

	double wall_time() const
	{
		return std::chrono::duration<double>(std::chrono::steady_clock::now() - m_trace_start).count();
	}

	// one line: wall clock seconds since start, then the text
	template <typename Format, typename... Params>
	void trace(Format &&fmt, Params &&... args)
	{
		if (!m_trace)
			return;
		// util::string_format is not affected by the C locale, unlike fprintf
		std::string const text = util::string_format("%10.3f ", wall_time()) + util::string_format(std::forward<Format>(fmt), std::forward<Params>(args)...);
		std::lock_guard<std::mutex> lock(m_trace_mutex);
		std::fputs(text.c_str(), m_trace);
		std::fflush(m_trace);
	}

	// emulation side figures of the trace, used by the emulation thread only
	struct trace_stats
	{
		double period_emu = -1.0;   // start of the current one-second summary, emulated and wall clock
		double period_wall = 0.0;
		unsigned ticks = 0;         // ticks of the link timer
		unsigned ticks_linked = 0;  // ... with both connections up and the link enabled
		unsigned starts = 0;        // START written by the master
		unsigned irqs = 0;
		unsigned frames_tx = 0;     // own frames sent
		unsigned frames_rx[8] = { 0, 0, 0, 0, 0, 0, 0, 0 }; // frames of other nodes received, by id
		unsigned frames_own = 0;    // own frames back from the ring
		unsigned frames_bad = 0;    // id above 7
		unsigned rx_max = 0;        // bytes waiting in the fifos
		unsigned tx_max = 0;
		double gap_max = 0.0;       // longest time without a frame of another node, emulated seconds
		double rtt_max = 0.0;       // longest time for an own frame to come back, emulated seconds
		double last_other = -1.0;   // emulated time of the last frame of another node
		double last_send[8] = { -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0, -1.0 };
		bool gap_reported = false;
		int connected = -1;
		unsigned mode = ~0U;
		unsigned ctrl = ~0U;        // without START and the interrupt enable
		unsigned changes = 0;       // mode and control changes; only the first ones of a second make a line
	} stats;

	unsigned rx_used() { return m_fifo_rx.used(); }
	unsigned tx_used() { return m_fifo_tx.used(); }

	void start()
	{

		m_thread = std::thread(
				[this] ()
				{
					LOG("network thread started\n");
					try {
						m_ioctx.run();
					} catch (const std::exception& e) {
						LOG("Exception in network thread: %s\n", e.what());
					} catch (...) { // Catch any other unknown exceptions
						LOG("Unknown exception in network thread\n");
					}
					LOG("network thread completed\n");
				});
	}

	void reset(std::string localhost, std::string localport, std::string remotehost, std::string remoteport)
	{
		asio::post(m_ioctx, 
				[this, localhost = std::move(localhost), localport = std::move(localport), remotehost = std::move(remotehost), remoteport = std::move(remoteport)] ()
				{
					std::error_code err;
					asio::ip::tcp::resolver resolver(m_ioctx);

					for (auto &&resolveIte : resolver.resolve(localhost, localport, asio::ip::tcp::resolver::flags::address_configured, err))
					{
						m_localaddr = resolveIte.endpoint();
						LOG("localhost = %s\n", *m_localaddr);
					}
					if (err)
					{
						LOG("localhost resolve error: %s\n", err.message());
					}

					for (auto &&resolveIte : resolver.resolve(remotehost, remoteport, asio::ip::tcp::resolver::flags::address_configured, err))
					{
						m_remoteaddr = resolveIte.endpoint();
						LOG("remotehost = %s\n", *m_remoteaddr);
					}
					if (err)
					{
						LOG("remotehost resolve error: %s\n", err.message());
					}

					if (m_acceptor.is_open())
						m_acceptor.close(err);
					if (m_sock_rx.is_open())
						m_sock_rx.close(err);
					if (m_sock_tx.is_open())
						m_sock_tx.close(err);
					m_timeout_tx.cancel();
					m_state_rx.store(0);
					m_state_tx.store(0);
					if (m_localaddr && m_remoteaddr)
						trace("net: reset, listen on %s, connect to %s\n", *m_localaddr, *m_remoteaddr);
					else
						trace("net: reset, address not resolved (local %s:%s, remote %s:%s)\n", localhost, localport, remotehost, remoteport);
					// what was queued for or received from the old connections is stale
					m_fifo_tx.consume(m_fifo_tx.used());
					m_rx_discard.store(m_fifo_rx.write_position(), std::memory_order_release);
					start_accept();
					start_connect();
				});
	}

	void stop()
	{
		asio::post(m_ioctx, 
				[this] ()
				{
					m_stopping = true;
					std::error_code err;
					if (m_acceptor.is_open())
						m_acceptor.close(err);
					if (m_sock_rx.is_open())
						m_sock_rx.close(err);
					if (m_sock_tx.is_open())
						m_sock_tx.close(err);
					m_timeout_tx.cancel();
					m_state_rx.store(0);
					m_state_tx.store(0);
					m_ioctx.stop();
				});
		m_work_guard.reset();
		if (m_thread.joinable()) {
			m_thread.join();
		}
	}

	void check_sockets()
	{
	}

	bool connected()
	{
		return m_state_rx.load() == 2 && m_state_tx.load() == 2;
	}

	unsigned receive(uint8_t *buffer, unsigned data_size)
	{
		// drop what was left over from a lost connection (the network thread only marks it)
		unsigned const discard = m_rx_discard.exchange(UINT_MAX, std::memory_order_acquire);
		if (discard != UINT_MAX)
			m_fifo_rx.discard_to(discard);

		if (m_state_rx.load() < 2)
			return UINT_MAX;

		if (data_size > m_fifo_rx.used())
			return 0;

		return m_fifo_rx.read(&buffer[0], data_size, false);
	}

	unsigned send(uint8_t *buffer, unsigned data_size)
	{
		if (m_state_tx.load() < 2)
			return UINT_MAX;

		if (data_size > m_fifo_tx.free())
		{
			LOG("TX buffer overflow\n");
			trace("net: TX buffer overflow, frame dropped\n");
			return UINT_MAX;
		}

		m_fifo_tx.write(&buffer[0], data_size);
		if (!m_sending.exchange(true))
			asio::post(m_ioctx,
					[this] ()
					{
						start_send_tx();
					});
		return data_size;
	}

private:
	class fifo
	{
	public:
		fifo() :
			m_wp(0),
			m_rp(0)
		{
		}

		unsigned write(uint8_t* buffer, unsigned data_size)
		{
			unsigned current_rp = m_rp.load(std::memory_order_acquire);
			unsigned current_wp = m_wp.load(std::memory_order_relaxed);

			// calculate free space
			unsigned data_free = (BUFFER_SIZE + current_rp - current_wp - 1) % BUFFER_SIZE;

			// sanity checks
			if (data_size > data_free)
				return UINT_MAX;
			if (data_size == 0)
				return 0;

			unsigned data_used = 0;

			// first part (up to end)
			unsigned block = std::min(data_size, BUFFER_SIZE - current_wp);
			std::copy_n(&buffer[0], block, &m_buffer[current_wp]);
			data_used += block;
			current_wp = (current_wp + block) % BUFFER_SIZE;

			// second part (from beginning, if wrapped)
			if (data_used < data_size)
			{
				block = data_size - data_used;
				std::copy_n(&buffer[data_used], block, &m_buffer[current_wp]);
				data_used += block;
				current_wp += block;
			}

			m_wp.store(current_wp, std::memory_order_release);
			return data_used;
		}

		unsigned read(uint8_t* buffer, unsigned data_size, bool peek)
		{
			unsigned current_wp = m_wp.load(std::memory_order_acquire);
			unsigned current_rp = m_rp.load(std::memory_order_relaxed);

			// calculate available data
			unsigned data_avail = (BUFFER_SIZE + current_wp - current_rp) % BUFFER_SIZE;

			// sanity checks
			if (data_size > data_avail)
				return UINT_MAX;
			if (data_size == 0)
				return 0;

			unsigned data_used = 0;

			// first part (up to end)
			unsigned block = std::min(data_size, BUFFER_SIZE - current_rp);
			std::copy_n(&m_buffer[current_rp], block, &buffer[0]);
			data_used += block;
			current_rp = (current_rp + data_used) % BUFFER_SIZE;

			// second part (from beginning, if wrapped)
			if (data_used < data_size)
			{
				block = data_size - data_used;
				std::copy_n(&m_buffer[current_rp], block, &buffer[data_used]);
				data_used += block;
				current_rp += block;
			}
			if (!peek)
			{
				m_rp.store(current_rp, std::memory_order_release);
			}
			return data_used;
		}

		void consume(unsigned data_size)
		{
			unsigned current_wp = m_wp.load(std::memory_order_acquire);
			unsigned current_rp = m_rp.load(std::memory_order_relaxed);

			//  available data
			unsigned data_avail = (BUFFER_SIZE + current_wp - current_rp) % BUFFER_SIZE;

			// sanity check
			if (data_size > data_avail)
				data_size = data_avail;

			current_rp = (current_rp + data_size) % BUFFER_SIZE;
			m_rp.store(current_rp, std::memory_order_release);
		}

		unsigned used()
		{
			unsigned current_wp = m_wp.load(std::memory_order_acquire);
			unsigned current_rp = m_rp.load(std::memory_order_acquire);
			return (BUFFER_SIZE + current_wp - current_rp) % BUFFER_SIZE;
		}

		unsigned free()
		{
			unsigned current_wp = m_wp.load(std::memory_order_acquire);
			unsigned current_rp = m_rp.load(std::memory_order_acquire);
			return (BUFFER_SIZE + current_rp - current_wp - 1 + BUFFER_SIZE) % BUFFER_SIZE;
		}

		// producer side: where the next byte will be written
		unsigned write_position() const
		{
			return m_wp.load(std::memory_order_relaxed);
		}

		// consumer side: drop what was written before a write_position() taken by the producer, unless it was read already
		void discard_to(unsigned position)
		{
			unsigned const current_wp = m_wp.load(std::memory_order_acquire);
			unsigned const current_rp = m_rp.load(std::memory_order_relaxed);
			unsigned const data_avail = (BUFFER_SIZE + current_wp - current_rp) % BUFFER_SIZE;
			if (((BUFFER_SIZE + position - current_rp) % BUFFER_SIZE) <= data_avail)
				m_rp.store(position, std::memory_order_release);
		}

	private:
		static constexpr unsigned BUFFER_SIZE = 0x80000;
		std::atomic<unsigned> m_wp;
		std::atomic<unsigned> m_rp;
		std::array<uint8_t, BUFFER_SIZE> m_buffer;
	};

	void start_accept()
	{
		if (m_stopping)
			return;

		std::error_code err;
		m_acceptor.open(m_localaddr->protocol(), err);
		m_acceptor.set_option(asio::ip::tcp::acceptor::reuse_address(true));
		if (!err)
		{
			m_acceptor.bind(*m_localaddr, err);
			if (!err)
			{
				m_acceptor.listen(1, err);
				if (!err)
				{
					osd_printf_verbose("k056230: RX listen on %s\n", *m_localaddr);
					m_acceptor.async_accept(
							[this] (std::error_code const &err, asio::ip::tcp::socket sock)
							{
								if (err)
								{
									if (err == asio::error::operation_aborted)
										return; // closed on purpose (reset, stop): whoever closed it listens again
									LOG("RX error accepting - %d %s\n", err.value(), err.message());
									trace("net: RX accept error %d %s\n", err.value(), err.message());
									std::error_code e;
									m_acceptor.close(e);
									m_state_rx.store(0);
									start_accept();
								}
								else
								{
									LOG("RX connection from %s\n", sock.remote_endpoint());
									trace("net: RX connection from %s\n", sock.remote_endpoint());
									std::error_code e;
									m_acceptor.close(e);
									m_sock_rx = std::move(sock);
									m_sock_rx.set_option(asio::socket_base::keep_alive(true));
									m_state_rx.store(2);
									start_receive_rx();
								}
							});
					m_state_rx.store(1);
				}
			}
		}
		if (err)
		{
			LOG("RX failed - %d %s\n", err.value(), err.message());
			trace("net: RX listen failed %d %s\n", err.value(), err.message());
		}
	}

	void start_connect()
	{
		if (m_stopping)
			return;

		std::error_code err;
		if (m_sock_tx.is_open())
			m_sock_tx.close(err);
		m_sock_tx.open(m_remoteaddr->protocol(), err);
		if (!err)
		{
			m_sock_tx.set_option(asio::ip::tcp::no_delay(true));
			m_sock_tx.set_option(asio::socket_base::keep_alive(true));
			osd_printf_verbose("k056230: TX connecting to %s\n", *m_remoteaddr);
			m_timeout_tx.expires_after(std::chrono::seconds(10));
			m_timeout_tx.async_wait(
					[this] (std::error_code const &err)
					{
						if (!err && m_state_tx.load() == 1)
						{
							osd_printf_verbose("k056230: TX connect timed out\n");
							trace("net: TX connect timed out\n");
							std::error_code e;
							m_sock_tx.close(e);
							m_state_tx.store(0);
							start_connect();
						}
					});
			m_sock_tx.async_connect(
					*m_remoteaddr,
					[this] (std::error_code const &err)
					{
						if (err == asio::error::operation_aborted)
							return; // closed on purpose (time-out, reset, stop): whoever closed it connects again
						m_timeout_tx.cancel();
						if (err)
						{
							osd_printf_verbose("k056230: TX connect error - %d %s\n", err.value(), err.message());
							// a peer that is not up yet refuses at once: report each kind of error once
							if (!m_connect_failures++ || (err.value() != m_connect_error))
								trace("net: TX connect error %d %s\n", err.value(), err.message());
							m_connect_error = err.value();
							std::error_code e;
							m_sock_tx.close(e);
							m_state_tx.store(0);
							start_connect();
						}
						else
						{
							LOG("TX connection established\n");
							trace("net: TX connected after %u failed attempts\n", m_connect_failures);
							m_connect_failures = 0;
							m_connect_error = 0;
							m_state_tx.store(2);
							if (m_fifo_tx.used() && !m_sending.exchange(true))
								start_send_tx();
						}
					});
			m_state_tx.store(1);
		}
	}

	void start_send_tx()
	{
		if (m_stopping || (m_state_tx.load() != 2))
		{
			// not connected: the connection handler starts sending again
			m_sending.store(false);
			return;
		}

		unsigned const pending = m_fifo_tx.used();
		if (!pending)
		{
			// nothing left: stop, unless the emulation thread queued data while it still saw us sending
			m_sending.store(false);
			if (m_fifo_tx.used() && !m_sending.exchange(true))
				start_send_tx();
			return;
		}

		unsigned used = m_fifo_tx.read(&m_buffer_tx[0], std::min<unsigned>(pending, m_buffer_tx.size()), true);
		m_sock_tx.async_write_some(
				asio::buffer(&m_buffer_tx[0], used),
				[this] (std::error_code const &err, std::size_t length)
				{
					m_fifo_tx.consume(length);
					if (err)
					{
						m_fifo_tx.consume(m_fifo_tx.used()); // this thread is the reader of the TX fifo
						m_sending.store(false);
						if (err == asio::error::operation_aborted)
							return; // closed on purpose (time-out, reset, stop): whoever closed it connects again
						LOG("TX connection error: %s\n", err.message().c_str());
						trace("net: TX send error %d %s\n", err.value(), err.message());
						std::error_code e;
						m_sock_tx.close(e);
						m_state_tx.store(0);
						start_connect();
					}
					else
					{
						start_send_tx();
					}
				});
	}

	void start_receive_rx()
	{
		if (m_stopping)
			return;

		m_sock_rx.async_read_some(
				asio::buffer(m_buffer_rx),
				[this] (std::error_code const &err, std::size_t length)
				{
					if (err || !length)
					{
						if (err == asio::error::operation_aborted)
							return; // closed on purpose (reset, stop): whoever closed it listens again
						if (err)
							LOG("RX connection error: %s\n", err.message());
						else
							LOG("RX connection lost\n");
						trace("net: RX connection lost (%d %s)\n", err.value(), err ? err.message() : std::string("closed by peer"));
						std::error_code e;
						m_sock_rx.close(e);
						m_state_rx.store(0);
						m_rx_discard.store(m_fifo_rx.write_position(), std::memory_order_release);
						start_accept();
					}
					else
					{
						if (UINT_MAX == m_fifo_rx.write(&m_buffer_rx[0], length))
						{
							LOG("RX buffer overflow\n");
							trace("net: RX buffer overflow, connection closed\n");
							std::error_code e;
							m_sock_rx.close(e);
							m_state_rx.store(0);
							m_rx_discard.store(m_fifo_rx.write_position(), std::memory_order_release);
							start_accept();
							return;
						}
						start_receive_rx();
					}
				});
	}

public:
	// used by LOG(), so it has to be accessible from outside
	template <typename Format, typename... Params>
	void logerror(Format &&fmt, Params &&... args) const
	{
		util::stream_format(
				std::cerr,
				"[%s] %s",
				m_device.tag(),
				util::string_format(std::forward<Format>(fmt), std::forward<Params>(args)...));
	}

private:

	k056230_device &m_device;
	std::thread m_thread;
	asio::io_context m_ioctx;
	std::FILE *m_trace = nullptr;
	unsigned m_connect_failures = 0;
	int m_connect_error = 0;
	std::mutex m_trace_mutex;
	std::chrono::steady_clock::time_point m_trace_start;
	asio::executor_work_guard<asio::io_context::executor_type> m_work_guard{m_ioctx.get_executor()};
	std::optional<asio::ip::tcp::endpoint> m_localaddr;
	std::optional<asio::ip::tcp::endpoint> m_remoteaddr;
	asio::ip::tcp::acceptor m_acceptor;
	asio::ip::tcp::socket m_sock_rx;
	asio::ip::tcp::socket m_sock_tx;
	asio::steady_timer m_timeout_tx;
	bool m_stopping;
	std::atomic_uint m_state_rx;
	std::atomic_uint m_state_tx;
	std::atomic_bool m_sending;     // a write is in flight or posted on the network thread
	std::atomic_uint m_rx_discard;  // RX fifo write position of a lost connection, UINT_MAX if none
	fifo m_fifo_rx;
	fifo m_fifo_tx;
	std::array<uint8_t, 0x400> m_buffer_rx;
	std::array<uint8_t, 0x400> m_buffer_tx;
};

DEFINE_DEVICE_TYPE(K056230, k056230_device, "k056230", "Konami 056230 LANC")
DEFINE_DEVICE_TYPE(K056230_VIPER, k056230_viper_device, "k056230_viper", "Konami Viper LANC")

k056230_device::k056230_device(const machine_config &mconfig, device_type type, const char *tag, device_t *owner, u32 clock)
	: device_t(mconfig, type, tag, owner, clock),
	m_ram(*this, "lanc_ram", 0x2000U, ENDIANNESS_BIG),
	m_irq_cb(*this)
{
}

k056230_device::k056230_device(const machine_config &mconfig, const char *tag, device_t *owner, u32 clock)
	: k056230_device(mconfig, K056230, tag, owner, clock)
{
}

void k056230_device::device_start()
{
	m_tick_timer = timer_alloc(FUNC(k056230_device::tick_timer_callback), this);
	m_tick_timer->adjust(attotime::never);

	auto ctx = std::make_unique<context>(*this);
	m_context = std::move(ctx);
	m_context->start();

	// state saving
	save_item(NAME(m_irq_enable));
	save_item(NAME(m_irq_state));
	save_item(NAME(m_status));

	save_item(NAME(m_linkenable));
	save_item(NAME(m_linkmaster));
	save_item(NAME(m_linkid));
	save_item(NAME(m_linkidm));
	save_item(NAME(m_linksize));
	save_item(NAME(m_txmode));
}

void k056230_device::device_reset()
{
	m_irq_enable = false;
	m_irq_state = CLEAR_LINE;
	m_status = 0;

	std::fill(std::begin(m_buffer), std::end(m_buffer), 0);

	auto const &opts = mconfig().options();
	m_context->reset(opts.comm_localhost(), opts.comm_localport(), opts.comm_remotehost(), opts.comm_remoteport());

	m_linkenable = false;
	m_linkmaster = false;
	m_linkid = 0;
	m_linkidm = 0;
	m_linksize = 0;
	m_txmode = 0;

	m_tick_timer->adjust(attotime::from_hz(800), 0, attotime::from_hz(800));

	if (m_context->tracing())
	{
		m_context->trace("emu %.3f: %s reset, system %s\n", machine().time().as_double(), tag(), machine().system().name);
		auto &st = m_context->stats;
		st.period_emu = -1.0;
		st.last_other = -1.0;
		std::fill(std::begin(st.last_send), std::end(st.last_send), -1.0);
		st.gap_reported = false;
		st.connected = -1;
		st.mode = st.ctrl = ~0U;
	}
}


void k056230_device::device_stop()
{
	m_tick_timer->adjust(attotime::never);

	m_context->stop();
	m_context.reset();
}

void k056230_device::regs_map(address_map &map)
{
	map(0x00, 0x00).lrw8(
		NAME([this] (offs_t offset) {
			/*
			status register bits:
			    2,1,0 = TID, transmit status
			    3     = RXD
			    4     = INTST-, 0 when INT
			    5     = RUNST, 1 when comms active
			    7,6   = unused
			*/
			u8 data = 0x08 | m_status;
			if (!machine().side_effects_disabled())
				LOGMASKED(LOG_REG_READS, "%s: Status Register read %02x\n", machine().describe_context(), data);
			return data;
		}),
		NAME([this] (offs_t offset, u8 data) {
			/*
			mode register bits:
			    2,1,0 = ID  - 0 to 7
			    4,3   = IDM - 0, 1, 3 valid, 2 invalid
			    5     = M/S - 1 means MASTER
			    6     = TXD
			    7     = TXM - 1 means TX line will be whatever TXD is set to. (not implemented)
			*/
			LOGMASKED(LOG_REG_WRITES, "%s: Mode Register write %02x\n", machine().describe_context(), data);
			set_mode(data);
		})
	),
	map(0x01, 0x01).lrw8(
		NAME([this] (offs_t offset) {
			/*
			crc error register bits:
			    each bit signals a receive error from the corrosponding main-id (bit 0 = id 0 etc.)
			*/
			const u8 res = 0x00;
			if (!machine().side_effects_disabled())
				LOGMASKED(LOG_REG_READS, "%s: CRC Error Register read %02x\n", machine().describe_context(), res);
			return res;
		}),
		NAME([this] (offs_t offset, u8 data) {
			/*
			control register bits:
			    0   = START
			    1   = INTPR - 1 enables int
			    2   = CRCR - 1 enables crc error register
			    4,3 = SIZE - 0 32byte, 1 64 byte, 2 128 byte, 3, 256 byte
			    5   = SLEEP- - 0 means disabled, 1 means enabled?
			    6   = H/S - comm speed - 0 = clk / 16, 1 = clk / 8
			    7   = unused
			*/
			LOGMASKED(LOG_REG_WRITES, "%s: Control Register write %02x\n", machine().describe_context(), data);
			set_ctrl(data);
		})
	);
	map(0x02, 0x02).lw8(
		NAME([this] (offs_t offset, u8 data) {
			/*
			sub-id register bits:
			    1,0     = SID, sub-id
			    3,2     = MSID, master sub-id
			    7,6,5,4 = unused
			*/
			LOGMASKED(LOG_REG_WRITES, "%s: regs_w: Sub ID Register = %02x\n", machine().describe_context(), data);
		})
	);
}

u8 k056230_device::ram_r(offs_t offset)
{
	const auto lanc_ram = (u8*)m_ram.target();
	u8 data = lanc_ram[offset & 0x1fff];
	if (!machine().side_effects_disabled())
		LOGMASKED(LOG_RAM_READS, "%s: Network RAM read [%04x (%04x)]: %02x\n", machine().describe_context(), offset, offset & 0x1fff, data);
	return data;
}

void k056230_device::ram_w(offs_t offset, u8 data)
{
	const auto lanc_ram = (u8*)m_ram.target();
	LOGMASKED(LOG_RAM_WRITES, "%s: Network RAM write [%04x (%04x)] = %02x\n", machine().describe_context(), offset, offset & 0x1fff, data);
	lanc_ram[offset & 0x1fff] = data;
}

void k056230_device::set_irq(int state)
{
	if (state != m_irq_state)
	{
		if (state == CLEAR_LINE)
			m_status |= 0x10;
		else
			m_status &= 0xef;

		m_irq_state = state;

		if (m_irq_enable)
			m_irq_cb(m_irq_state);
	}
}

void k056230_device::set_mode(u8 data)
{
	if (m_context->tracing() && (m_context->stats.mode != data))
	{
		if (++m_context->stats.changes <= TRACE_CHANGES)
			m_context->trace("emu %.3f: mode %02x (id %u, idm %u, master %d)\n", machine().time().as_double(), data, data & 0x07, (data & 0x18) >> 3, BIT(data, 5));
		m_context->stats.mode = data;
	}

	m_linkid = data & 0x07;
	m_linkidm = (data & 0x18) >> 3;
	if (m_linkidm == 2)
		logerror("set_mode: %02x invalid IDM selected\n", data);
	m_linkmaster = bool(BIT(data, 5));
	// ignore bit 6 (TXD) for now
	if (data & 0x80)
		logerror("set_mode: %02x manual tx/rx mode NOT implemented\n", data);
}

void k056230_device::set_ctrl(u8 data)
{
	if (m_context->tracing())
	{
		auto &st = m_context->stats;
		// START and the interrupt enable change all the time: only the other bits make a line
		if (st.ctrl != (data & 0xfcU))
		{
			if (++st.changes <= TRACE_CHANGES)
				m_context->trace("emu %.3f: control %02x (irq %d, size %u, link %d)\n", machine().time().as_double(), data, BIT(data, 1), (data & 0x18) >> 3, BIT(data, 5));
			st.ctrl = data & 0xfc;
		}
		if (BIT(data, 0))
			st.starts++;
	}

	bool start = bool(BIT(data, 0));
	if (!bool(BIT(data, 1)))
	{
		set_irq(CLEAR_LINE);
	}
	m_irq_enable = bool(BIT(data, 1));
	// ignore bit 2 (CRCR) for now
	m_linksize = (data & 0x18) >> 3;
	m_linkenable = bool(BIT(data, 5));
	// ignore bit 6 (H/S) for now
	// ignore bit 7 (unused)

	if (m_linkenable)
	{
		if (m_linkid == 0x00)
		{
			if (start)
			{
				// master (start)
				m_txmode = 0x01;
				m_status |= 0x20;
			}
			else
			{
				// master (stop)
				m_txmode = 0x02;
				m_status &= 0xdf;
			}
		}
		else
		{
			// slave
			m_txmode = 0x03;
			m_status |= 0x20;
		}
	} else {
		// (disabled)
		m_status &= 0xdf;
		m_txmode = 0x00;
	}
}

TIMER_CALLBACK_MEMBER(k056230_device::tick_timer_callback)
{
	comm_tick();
}

void k056230_device::comm_tick()
{
	m_context->check_sockets();

	bool const tracing = m_context->tracing();
	auto &st = m_context->stats;
	double const now = tracing ? machine().time().as_double() : 0.0;
	if (tracing)
		trace_tick(now);

	if (m_linkenable)
	{
		// if both sockets are there check ring
		if (m_context->connected())
		{
			unsigned frame_size = 1 << (5 + m_linksize);
			unsigned data_size = frame_size + 1;

			bool raise_irq = (m_irq_state == ASSERT_LINE);

			if (tracing)
			{
				st.ticks_linked++;
				st.rx_max = std::max(st.rx_max, m_context->rx_used());
				if (!st.gap_reported && (st.last_other >= 0.0) && ((now - st.last_other) > 0.1))
				{
					m_context->trace("emu %.3f: no frame of another node for 100 ms, rx fifo %u bytes, tx fifo %u bytes\n", now, m_context->rx_used(), m_context->tx_used());
					st.gap_reported = true;
				}
			}

			if (m_txmode >= 0x00)
			{
				// try to read one message
				unsigned recv = read_frame(data_size);
				while (recv > 0)
				{
					// check if valid id
					u8 idx = m_buffer[0];

					if (tracing)
						trace_frame(now, idx);

					if (idx <= 0x07)
					{
						// if not own message
						if ((idx | m_linkidm) != (m_linkid | m_linkidm))
						{
							// save message to ram
							unsigned frame_start = idx * 0x0100;

							const auto lanc_ram = (u8*)m_ram.target();
							std::copy_n(&m_buffer[1], frame_size, &lanc_ram[frame_start]);

							// forward message to other nodes
							send_frame(data_size);
						}

						if (idx == 0)
							m_txmode &= 0xfd;
					}

					// try to read another message
					recv = read_frame(data_size);
				}
			}

			if (m_txmode == 0x01)
			{
				// send local data to network
				for (unsigned j = 0; j <= m_linkidm; j++)
				{
					comm_send(m_linkid + j, frame_size, data_size);
				}

				// disable transmission
				m_txmode = 0x02;

				raise_irq = true;
			}

			// raise irq
			if (raise_irq)
			{
				if (tracing && (m_irq_state != ASSERT_LINE))
					st.irqs++;
				set_irq(ASSERT_LINE);
			}

			if (tracing)
				st.tx_max = std::max(st.tx_max, m_context->tx_used());
		}
	}
}

void k056230_device::comm_send(u8 idx, unsigned frame_size, unsigned data_size)
{
	unsigned frame_start = idx * 0x100;

	m_buffer[0] = idx;
	const auto lanc_ram = (u8*)m_ram.target();
	std::copy_n(&lanc_ram[frame_start], frame_size, &m_buffer[1]);

	if (m_context->tracing())
	{
		m_context->stats.frames_tx++;
		m_context->stats.last_send[idx & 7] = machine().time().as_double();
	}

	send_frame(data_size);
}

// one line a second of emulated time, and a line when the connections come or go
void k056230_device::trace_tick(double now)
{
	auto &st = m_context->stats;
	if (st.period_emu < 0.0)
	{
		st.period_emu = now;
		st.period_wall = m_context->wall_time();
	}
	else if ((now - st.period_emu) >= 1.0)
	{
		double const wall = m_context->wall_time();
		double const speed = (wall > st.period_wall) ? ((now - st.period_emu) * 100.0 / (wall - st.period_wall)) : 0.0;
		m_context->trace(
				"emu %.3f: speed %.0f%%, ticks %u linked %u, starts %u, irqs %u, tx %u, rx %u %u %u %u %u %u %u %u, own back %u, bad %u, "
				"rx fifo max %u, tx fifo max %u, longest gap %.1f ms, longest round trip %.1f ms, mode/control changes %u, en %d id %u idm %u size %u txmode %u\n",
				now, speed, st.ticks, st.ticks_linked, st.starts, st.irqs, st.frames_tx,
				st.frames_rx[0], st.frames_rx[1], st.frames_rx[2], st.frames_rx[3], st.frames_rx[4], st.frames_rx[5], st.frames_rx[6], st.frames_rx[7],
				st.frames_own, st.frames_bad, st.rx_max, st.tx_max, st.gap_max * 1000.0, st.rtt_max * 1000.0, st.changes,
				m_linkenable ? 1 : 0, m_linkid, m_linkidm, m_linksize, m_txmode);
		st.period_emu = now;
		st.period_wall = wall;
		st.ticks = st.ticks_linked = st.starts = st.irqs = st.frames_tx = st.frames_own = st.frames_bad = st.changes = 0;
		std::fill(std::begin(st.frames_rx), std::end(st.frames_rx), 0U);
		st.rx_max = st.tx_max = 0;
		st.gap_max = st.rtt_max = 0.0;
	}
	st.ticks++;

	int const connected = m_context->connected() ? 1 : 0;
	if (connected != st.connected)
	{
		m_context->trace("emu %.3f: both connections %s\n", now, connected ? "up" : "not up");
		st.connected = connected;
	}
}

void k056230_device::trace_frame(double now, u8 idx)
{
	auto &st = m_context->stats;
	if (idx > 0x07)
	{
		if (!st.frames_bad++)
			m_context->trace("emu %.3f: frame with id %02x\n", now, idx);
	}
	else if ((idx | m_linkidm) != (m_linkid | m_linkidm))
	{
		st.frames_rx[idx]++;
		if (st.last_other >= 0.0)
		{
			double const gap = now - st.last_other;
			st.gap_max = std::max(st.gap_max, gap);
			if (st.gap_reported)
				m_context->trace("emu %.3f: frames again after %.1f ms (id %u), rx fifo %u bytes\n", now, gap * 1000.0, idx, m_context->rx_used());
		}
		st.last_other = now;
		st.gap_reported = false;
	}
	else
	{
		st.frames_own++;
		if (st.last_send[idx] >= 0.0)
			st.rtt_max = std::max(st.rtt_max, now - st.last_send[idx]);
	}
}

unsigned k056230_device::read_frame(unsigned data_size)
{
	unsigned bytes_read = m_context->receive(&m_buffer[0], data_size);
	if (bytes_read == UINT_MAX)
	{
		// error case, do nothing
		return 0;
	}
	return bytes_read;
}

void k056230_device::send_frame(unsigned data_size)
{
	unsigned bytes_sent = m_context->send(&m_buffer[0], data_size);
	if (bytes_sent == UINT_MAX)
	{
		// error case, do nothing
	}
}


/****************************************
 *
 * konami/viper.cpp superset overrides
 *
 ***************************************/

k056230_viper_device::k056230_viper_device(const machine_config &mconfig, const char *tag, device_t *owner, u32 clock)
	: k056230_device(mconfig, K056230_VIPER, tag, owner, clock)
{
}

void k056230_viper_device::device_reset()
{
	k056230_device::device_reset();
	m_control = 0;
	m_unk[0] = m_unk[1] = 0;
}

void k056230_viper_device::regs_map(address_map &map)
{
	map(0x00, 0x00).lw8(
		NAME([this] (offs_t offset, u8 data) {
			LOGMASKED(LOG_REG_WRITES, "%s: network_id_w = %02x\n", machine().describe_context(), data);
		})
	);
	map(0x01, 0x01).lw8(
		NAME([this] (offs_t offset, u8 data) {
			// HACK: more irq bad juju
			if (!BIT(data, 0))
			{
				m_status = 0;
				m_irq_state = CLEAR_LINE;
			}
			else
			{
				if (m_irq_enable)
					m_irq_state = ASSERT_LINE;
			}

			if (BIT(data, 3))
				m_status = 0x10;

			m_irq_cb(m_irq_state);

			// TODO: is this readback-able?
			m_control = data;
			LOGMASKED(LOG_REG_WRITES, "%s: control_w: %02x\n", machine().describe_context(), m_control);
		})
	);
	map(0x02, 0x02).lr8(
		NAME([this] (offs_t offset) {
			if (!machine().side_effects_disabled())
				LOGMASKED(LOG_REG_READS, "%s: status_r: %02x\n", machine().describe_context(), m_status);
			return m_status;
		})
	);
	// TODO: unknown regs
	map(0x03, 0x04).lrw8(
		NAME([this] (offs_t offset) {
			if (!machine().side_effects_disabled())
				LOGMASKED(LOG_REG_READS, "%s: unk%d_r\n", machine().describe_context(), offset + 3, m_unk[offset]);
			return m_unk[offset];
		}),
		NAME([this] (offs_t offset, u8 data) {
			LOGMASKED(LOG_REG_WRITES, "%s: unk%d_w %02x\n", machine().describe_context(), offset + 3, m_unk[offset], data);
			m_unk[offset] = data;
		})
	);
	map(0x05, 0x05).lw8(
		NAME([this] (offs_t offset, u8 data) {
			// TODO: should sync if an irq is already there
			m_irq_enable = bool(BIT(data, 0));
			LOGMASKED(LOG_REG_WRITES, "%s: irq enable: %02x\n", machine().describe_context(), data);
		})
	);
}
