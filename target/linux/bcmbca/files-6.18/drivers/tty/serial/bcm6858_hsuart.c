// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Broadcom BCM68580 / BCMBCA High-Speed UART (HS_UART) serial driver.
 *
 * Used on Sony NSD-G3000T (BCM68580 Rev B0) to drive the on-board
 * Silicon Labs ZGM130S Z-Wave 700 Series SoC (SerialAPI @ 115200 8N1)
 * via /dev/ttyHS0 (MMIO 0xff858400, GIC SPI 93, 50 MHz periph clock,
 * GPIO 16 RXD / GPIO 17 TXD pinmux func 2, optional GPIO 18 reset-gpios).
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/serial.h>
#include <linux/serial_core.h>
#include <linux/slab.h>
#include <linux/tty.h>
#include <linux/tty_flip.h>

#define BCM6858_HSUART_DEV_NAME	"ttyHS"
#define BCM6858_HSUART_NR	2
#define BCM6858_HSUART_FIFOSIZE	1040

/* Register offsets relative to HS_UART base (0xff858400 on BCM68580) */
#define HSUART_FIFO_CTRL	0x014
#define HSUART_DATA		0x01c
#define HSUART_INT_STAT		0x084
#define HSUART_INT_EN		0x0a8
#define HSUART_DHBR		0x180
#define HSUART_DLBR		0x184
#define HSUART_FCR		0x190
#define HSUART_LCR		0x19c
#define HSUART_MCR		0x1a0
#define HSUART_LSR		0x1a4
#define HSUART_MSR		0x1a8
#define HSUART_RFL		0x1ac
#define HSUART_TFL		0x1b0
#define HSUART_RFC		0x1b4
#define HSUART_ESC		0x1b8
#define HSUART_HOPKT_LEN	0x1c8
#define HSUART_HIPKT_LEN	0x1cc
#define HSUART_HO_BSIZE		0x1d0
#define HSUART_HI_BSIZE		0x1d4
#define HSUART_HO_BSTAT		0x1d8
#define HSUART_HI_BSTAT		0x1dc

/* INT_STAT / INT_EN bits */
#define HSUART_INT_TX_FULL	BIT(0)
#define HSUART_INT_TX_LOW	BIT(1)
#define HSUART_INT_RX_RDY	BIT(2)
#define HSUART_INT_RX_EMPTY	BIT(3)
#define HSUART_INT_RX_ERR_FE	BIT(5)
#define HSUART_INT_RX_ERR_BRK	BIT(6)
#define HSUART_INT_CTS		BIT(7)
#define HSUART_INT_ALL		0xff

/* LCR bits */
#define HSUART_LCR_STOP2	BIT(0)
#define HSUART_LCR_PARENB	BIT(1)
#define HSUART_LCR_EVENPAR	BIT(2)
#define HSUART_LCR_RXEN		BIT(3)
#define HSUART_LCR_BRK		BIT(4)
#define HSUART_LCR_TXEN		BIT(5)
#define HSUART_LCR_RTSOEN	BIT(6)

/* MCR bits */
#define HSUART_MCR_EN		BIT(0)
#define HSUART_MCR_RTS		BIT(1)
#define HSUART_MCR_LOOP		BIT(3)
#define HSUART_MCR_AUTO_RTSCTS	BIT(5)
#define HSUART_MCR_INIT		BIT(7)

/* LSR bits */
#define HSUART_LSR_OE		BIT(0)
#define HSUART_LSR_TX_BUSY	BIT(2)
#define HSUART_LSR_TX_READY	BIT(5)

/* MSR bits (active-low) */
#define HSUART_MSR_CTS_N	BIT(0)
#define HSUART_MSR_RTS_N	BIT(1)

struct bcm6858_hsuart_port {
	struct uart_port port;
	struct clk *clk;
	struct gpio_desc *reset_gpio;
};

static struct bcm6858_hsuart_port *bcm6858_hsuart_ports[BCM6858_HSUART_NR];

static inline u32 hsuart_readl(struct uart_port *port, u32 reg)
{
	return readl(port->membase + reg);
}

static inline void hsuart_writel(struct uart_port *port, u32 reg, u32 val)
{
	writel(val, port->membase + reg);
}

static unsigned int bcm6858_hsuart_tx_empty(struct uart_port *port)
{
	return (hsuart_readl(port, HSUART_LSR) & HSUART_LSR_TX_BUSY) ? 0 : TIOCSER_TEMT;
}

static void bcm6858_hsuart_set_mctrl(struct uart_port *port, unsigned int mctrl)
{
	u32 mcr = hsuart_readl(port, HSUART_MCR);

	if (mcr & HSUART_MCR_AUTO_RTSCTS)
		return;

	if (mctrl & TIOCM_RTS)
		mcr |= HSUART_MCR_RTS;
	else
		mcr &= ~HSUART_MCR_RTS;
	hsuart_writel(port, HSUART_MCR, mcr);
}

static unsigned int bcm6858_hsuart_get_mctrl(struct uart_port *port)
{
	u32 msr = hsuart_readl(port, HSUART_MSR);
	unsigned int mctrl = TIOCM_DSR | TIOCM_CAR;

	if (!(msr & HSUART_MSR_CTS_N))
		mctrl |= TIOCM_CTS;
	if (!(msr & HSUART_MSR_RTS_N))
		mctrl |= TIOCM_RTS;
	return mctrl;
}

static void bcm6858_hsuart_stop_tx(struct uart_port *port)
{
	u32 ie = hsuart_readl(port, HSUART_INT_EN);

	hsuart_writel(port, HSUART_INT_EN, ie & ~HSUART_INT_TX_LOW);
}

static void bcm6858_hsuart_tx_chars(struct uart_port *port)
{
	struct tty_port *tport = &port->state->port;
	unsigned char ch;

	if (port->x_char) {
		if (hsuart_readl(port, HSUART_INT_STAT) & HSUART_INT_TX_FULL) {
			hsuart_writel(port, HSUART_INT_STAT, HSUART_INT_TX_LOW);
			hsuart_writel(port, HSUART_INT_EN,
				      hsuart_readl(port, HSUART_INT_EN) | HSUART_INT_TX_LOW);
			return;
		}
		hsuart_writel(port, HSUART_DATA, port->x_char);
		port->icount.tx++;
		port->x_char = 0;
		return;
	}

	if (uart_tx_stopped(port)) {
		bcm6858_hsuart_stop_tx(port);
		return;
	}

	while (!kfifo_is_empty(&tport->xmit_fifo)) {
		if (hsuart_readl(port, HSUART_INT_STAT) & HSUART_INT_TX_FULL) {
			hsuart_writel(port, HSUART_INT_STAT, HSUART_INT_TX_LOW);
			hsuart_writel(port, HSUART_INT_EN,
				      hsuart_readl(port, HSUART_INT_EN) | HSUART_INT_TX_LOW);
			break;
		}
		if (!uart_fifo_get(port, &ch))
			break;
		hsuart_writel(port, HSUART_DATA, ch);
	}

	if (kfifo_len(&tport->xmit_fifo) < WAKEUP_CHARS)
		uart_write_wakeup(port);

	if (kfifo_is_empty(&tport->xmit_fifo))
		bcm6858_hsuart_stop_tx(port);
}

static void bcm6858_hsuart_start_tx(struct uart_port *port)
{
	bcm6858_hsuart_tx_chars(port);
}

static void bcm6858_hsuart_stop_rx(struct uart_port *port)
{
	u32 ie = hsuart_readl(port, HSUART_INT_EN);

	hsuart_writel(port, HSUART_INT_EN, ie & ~HSUART_INT_RX_RDY);
}

static void bcm6858_hsuart_break_ctl(struct uart_port *port, int break_state)
{
	unsigned long flags;
	u32 lcr;

	uart_port_lock_irqsave(port, &flags);
	lcr = hsuart_readl(port, HSUART_LCR);
	if (break_state)
		lcr |= HSUART_LCR_BRK;
	else
		lcr &= ~HSUART_LCR_BRK;
	hsuart_writel(port, HSUART_LCR, lcr);
	uart_port_unlock_irqrestore(port, flags);
}

static void bcm6858_hsuart_rx_chars(struct uart_port *port)
{
	struct tty_port *tport = &port->state->port;
	u32 stat, lsr;
	unsigned int max_chars = 256;
	int pushed = 0;

	hsuart_writel(port, HSUART_INT_STAT, HSUART_INT_RX_EMPTY);

	while (max_chars--) {
		stat = hsuart_readl(port, HSUART_INT_STAT);
		if (stat & HSUART_INT_RX_EMPTY)
			break;

		lsr = hsuart_readl(port, HSUART_LSR);
		if (lsr & HSUART_LSR_OE) {
			port->icount.overrun++;
			tty_insert_flip_char(tport, 0, TTY_OVERRUN);
			pushed++;
		}

		u8 ch = (u8)hsuart_readl(port, HSUART_DATA);
		u8 flag = TTY_NORMAL;

		if (stat & (HSUART_INT_RX_ERR_FE | HSUART_INT_RX_ERR_BRK)) {
			if (stat & HSUART_INT_RX_ERR_BRK) {
				port->icount.brk++;
				if (uart_handle_break(port)) {
					hsuart_writel(port, HSUART_INT_STAT,
						      HSUART_INT_RX_ERR_FE | HSUART_INT_RX_ERR_BRK);
					continue;
				}
				flag = TTY_BREAK;
			} else {
				port->icount.frame++;
				flag = TTY_FRAME;
			}
			hsuart_writel(port, HSUART_INT_STAT,
				      HSUART_INT_RX_ERR_FE | HSUART_INT_RX_ERR_BRK);
		}

		port->icount.rx++;
		tty_insert_flip_char(tport, ch, flag);
		pushed++;
	}

	if (pushed)
		tty_flip_buffer_push(tport);
}

static irqreturn_t bcm6858_hsuart_irq(int irq, void *dev_id)
{
	struct uart_port *port = dev_id;
	u32 stat, mask, active;

	uart_port_lock(port);
	stat = hsuart_readl(port, HSUART_INT_STAT);
	mask = hsuart_readl(port, HSUART_INT_EN);
	active = stat & mask;

	if (active & HSUART_INT_RX_RDY)
		bcm6858_hsuart_rx_chars(port);

	if (active & HSUART_INT_TX_LOW)
		bcm6858_hsuart_tx_chars(port);

	if (active & HSUART_INT_CTS) {
		u32 msr = hsuart_readl(port, HSUART_MSR);
		uart_handle_cts_change(port, !(msr & HSUART_MSR_CTS_N));
	}

	if (active)
		hsuart_writel(port, HSUART_INT_STAT, active);

	uart_port_unlock(port);
	return IRQ_HANDLED;
}

static int bcm6858_hsuart_startup(struct uart_port *port)
{
	unsigned long flags;
	unsigned int loops = 10000;
	int ret;

	ret = request_irq(port->irq, bcm6858_hsuart_irq, 0,
			  dev_name(port->dev), port);
	if (ret)
		return ret;

	uart_port_lock_irqsave(port, &flags);

	hsuart_writel(port, HSUART_LCR, 0);
	hsuart_writel(port, HSUART_MCR, 0);
	hsuart_writel(port, HSUART_FIFO_CTRL, 0x2);
	hsuart_writel(port, HSUART_INT_STAT, HSUART_INT_ALL);
	hsuart_writel(port, HSUART_INT_EN, 0);
	hsuart_writel(port, HSUART_FCR, 0);
	hsuart_writel(port, HSUART_LCR, HSUART_LCR_RTSOEN);
	hsuart_writel(port, HSUART_MCR, HSUART_MCR_INIT);

	/* FIFO watermarks matching stock BCM68580 HS_UART init */
	hsuart_writel(port, HSUART_TFL, 100);
	hsuart_writel(port, HSUART_RFC, 1039);
	hsuart_writel(port, HSUART_ESC, 218);
	hsuart_writel(port, HSUART_HOPKT_LEN, 0);
	hsuart_writel(port, HSUART_HIPKT_LEN, 0);
	hsuart_writel(port, HSUART_HO_BSTAT, 3);
	hsuart_writel(port, HSUART_HI_BSTAT, 3);
	hsuart_writel(port, HSUART_RFL, 1);

	/* Drain any stale RX FIFO bytes */
	while (!(hsuart_readl(port, HSUART_INT_STAT) & HSUART_INT_RX_EMPTY) && loops--)
		(void)hsuart_readl(port, HSUART_DATA);

	/* Enable TX & RX and activate UART */
	hsuart_writel(port, HSUART_LCR,
		      hsuart_readl(port, HSUART_LCR) | HSUART_LCR_TXEN | HSUART_LCR_RXEN);
	hsuart_writel(port, HSUART_MCR,
		      hsuart_readl(port, HSUART_MCR) | HSUART_MCR_EN);

	loops = 10000;
	while ((hsuart_readl(port, HSUART_LSR) & HSUART_LSR_TX_BUSY) && loops--) {
		if (hsuart_readl(port, HSUART_LSR) & HSUART_LSR_TX_READY)
			break;
		cpu_relax();
	}

	hsuart_writel(port, HSUART_INT_EN, HSUART_INT_RX_RDY);
	uart_port_unlock_irqrestore(port, flags);

	return 0;
}

static void bcm6858_hsuart_shutdown(struct uart_port *port)
{
	unsigned long flags;

	uart_port_lock_irqsave(port, &flags);
	hsuart_writel(port, HSUART_INT_EN, 0);
	hsuart_writel(port, HSUART_INT_STAT, HSUART_INT_ALL);
	hsuart_writel(port, HSUART_HI_BSIZE, 0);
	hsuart_writel(port, HSUART_HO_BSIZE, 0);
	hsuart_writel(port, HSUART_LCR, 0);
	hsuart_writel(port, HSUART_MCR, 0);
	uart_port_unlock_irqrestore(port, flags);

	free_irq(port->irq, port);
}

static void bcm6858_hsuart_set_termios(struct uart_port *port,
				       struct ktermios *new,
				       const struct ktermios *old)
{
	unsigned long flags;
	unsigned int baud, div, extra, dhbr;
	unsigned int loops = 10000;
	u32 lcr, mcr, ie;

	baud = uart_get_baud_rate(port, new, old, 9600, port->uartclk / 8);

	uart_port_lock_irqsave(port, &flags);

	while ((hsuart_readl(port, HSUART_LSR) & HSUART_LSR_TX_BUSY) && loops--)
		cpu_relax();

	div = port->uartclk / (baud * 16);
	if (div > 0 && div <= 255) {
		hsuart_writel(port, HSUART_DLBR, 256 - div);
		mcr = hsuart_readl(port, HSUART_MCR) & ~HSUART_MCR_LOOP;
		hsuart_writel(port, HSUART_MCR, mcr);

		/* Fractional extra-cycle adjustment matching stock hs_uart_set_termios */
		extra = (((port->uartclk * 10) / baud + 5) - div * 160) / 10;
		if (extra > 0 && extra <= 16) {
			u32 half = extra >> 1;
			dhbr = (half | (half << 4)) + (extra & 1);
		} else {
			dhbr = 0;
		}
		hsuart_writel(port, HSUART_DHBR, dhbr);
	}

	lcr = hsuart_readl(port, HSUART_LCR);
	if (new->c_cflag & CSTOPB)
		lcr |= HSUART_LCR_STOP2;
	else
		lcr &= ~HSUART_LCR_STOP2;

	if (new->c_cflag & PARENB) {
		lcr |= HSUART_LCR_PARENB;
		if (new->c_cflag & PARODD)
			lcr &= ~HSUART_LCR_EVENPAR;
		else
			lcr |= HSUART_LCR_EVENPAR;
	} else {
		lcr &= ~HSUART_LCR_PARENB;
	}
	hsuart_writel(port, HSUART_LCR, lcr);

	mcr = hsuart_readl(port, HSUART_MCR);
	ie = hsuart_readl(port, HSUART_INT_EN);
	if (new->c_cflag & CRTSCTS) {
		mcr = (mcr & ~HSUART_MCR_RTS) | HSUART_MCR_AUTO_RTSCTS;
		ie |= HSUART_INT_CTS;
	} else {
		mcr &= ~HSUART_MCR_AUTO_RTSCTS;
		ie &= ~HSUART_INT_CTS;
	}
	hsuart_writel(port, HSUART_MCR, mcr);
	hsuart_writel(port, HSUART_INT_EN, ie);

	uart_update_timeout(port, new->c_cflag, baud);
	port->read_status_mask = 0;
	port->ignore_status_mask = 0;

	uart_port_unlock_irqrestore(port, flags);
}

static const char *bcm6858_hsuart_type(struct uart_port *port)
{
	return (port->type == PORT_BCM63XX) ? "BCM6858_HSUART" : NULL;
}

static void bcm6858_hsuart_release_port(struct uart_port *port)
{
}

static int bcm6858_hsuart_request_port(struct uart_port *port)
{
	return 0;
}

static void bcm6858_hsuart_config_port(struct uart_port *port, int flags)
{
	if (flags & UART_CONFIG_TYPE)
		port->type = PORT_BCM63XX;
}

static int bcm6858_hsuart_verify_port(struct uart_port *port,
				      struct serial_struct *ser)
{
	return 0;
}

static const struct uart_ops bcm6858_hsuart_ops = {
	.tx_empty	= bcm6858_hsuart_tx_empty,
	.set_mctrl	= bcm6858_hsuart_set_mctrl,
	.get_mctrl	= bcm6858_hsuart_get_mctrl,
	.stop_tx	= bcm6858_hsuart_stop_tx,
	.start_tx	= bcm6858_hsuart_start_tx,
	.stop_rx	= bcm6858_hsuart_stop_rx,
	.break_ctl	= bcm6858_hsuart_break_ctl,
	.startup	= bcm6858_hsuart_startup,
	.shutdown	= bcm6858_hsuart_shutdown,
	.set_termios	= bcm6858_hsuart_set_termios,
	.type		= bcm6858_hsuart_type,
	.release_port	= bcm6858_hsuart_release_port,
	.request_port	= bcm6858_hsuart_request_port,
	.config_port	= bcm6858_hsuart_config_port,
	.verify_port	= bcm6858_hsuart_verify_port,
};

static struct uart_driver bcm6858_hsuart_driver = {
	.owner		= THIS_MODULE,
	.driver_name	= "bcm6858_hsuart",
	.dev_name	= BCM6858_HSUART_DEV_NAME,
	.nr		= BCM6858_HSUART_NR,
};

static int bcm6858_hsuart_probe(struct platform_device *pdev)
{
	struct bcm6858_hsuart_port *hport;
	struct resource *res;
	int line, irq, ret;

	line = of_alias_get_id(pdev->dev.of_node, "hsuart");
	if (line < 0)
		line = 0;
	if (line >= BCM6858_HSUART_NR || bcm6858_hsuart_ports[line])
		return -EBUSY;

	hport = devm_kzalloc(&pdev->dev, sizeof(*hport), GFP_KERNEL);
	if (!hport)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -ENODEV;

	hport->port.membase = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(hport->port.membase))
		return PTR_ERR(hport->port.membase);

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	hport->clk = devm_clk_get_optional(&pdev->dev, NULL);
	if (IS_ERR(hport->clk))
		return PTR_ERR(hport->clk);

	if (hport->clk) {
		ret = clk_prepare_enable(hport->clk);
		if (ret)
			return ret;
		hport->port.uartclk = clk_get_rate(hport->clk);
	}
	if (!hport->port.uartclk)
		hport->port.uartclk = 50000000;

	/* Optional attached device reset GPIO (e.g. ZGM130S Z-Wave reset on GPIO 18) */
	hport->reset_gpio = devm_gpiod_get_optional(&pdev->dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(hport->reset_gpio)) {
		ret = PTR_ERR(hport->reset_gpio);
		goto err_clk;
	}
	if (hport->reset_gpio) {
		/* Brief active reset pulse then release so ZGM130S boots cleanly into SerialAPI */
		msleep(20);
		gpiod_set_value_cansleep(hport->reset_gpio, 0);
		msleep(50);
	}

	hport->port.dev = &pdev->dev;
	hport->port.mapbase = res->start;
	hport->port.irq = irq;
	hport->port.iotype = UPIO_MEM;
	hport->port.fifosize = BCM6858_HSUART_FIFOSIZE;
	hport->port.ops = &bcm6858_hsuart_ops;
	hport->port.flags = UPF_BOOT_AUTOCONF;
	hport->port.line = line;

	ret = uart_add_one_port(&bcm6858_hsuart_driver, &hport->port);
	if (ret)
		goto err_clk;

	bcm6858_hsuart_ports[line] = hport;
	platform_set_drvdata(pdev, hport);
	dev_info(&pdev->dev, "BCM68580 HS_UART /dev/%s%d @ %pa irq %d clk %u Hz\n",
		 BCM6858_HSUART_DEV_NAME, line, &res->start, irq, hport->port.uartclk);
	return 0;

err_clk:
	if (hport->clk)
		clk_disable_unprepare(hport->clk);
	return ret;
}

static void bcm6858_hsuart_remove(struct platform_device *pdev)
{
	struct bcm6858_hsuart_port *hport = platform_get_drvdata(pdev);

	uart_remove_one_port(&bcm6858_hsuart_driver, &hport->port);
	bcm6858_hsuart_ports[hport->port.line] = NULL;
	if (hport->clk)
		clk_disable_unprepare(hport->clk);
}

static const struct of_device_id bcm6858_hsuart_of_match[] = {
	{ .compatible = "brcm,bcm6858-hs-uart" },
	{ }
};
MODULE_DEVICE_TABLE(of, bcm6858_hsuart_of_match);

static struct platform_driver bcm6858_hsuart_platform_driver = {
	.probe		= bcm6858_hsuart_probe,
	.remove		= bcm6858_hsuart_remove,
	.driver		= {
		.name		= "bcm6858-hsuart",
		.of_match_table	= bcm6858_hsuart_of_match,
	},
};

static int __init bcm6858_hsuart_init(void)
{
	int ret;

	ret = uart_register_driver(&bcm6858_hsuart_driver);
	if (ret)
		return ret;

	ret = platform_driver_register(&bcm6858_hsuart_platform_driver);
	if (ret)
		uart_unregister_driver(&bcm6858_hsuart_driver);
	return ret;
}

static void __exit bcm6858_hsuart_exit(void)
{
	platform_driver_unregister(&bcm6858_hsuart_platform_driver);
	uart_unregister_driver(&bcm6858_hsuart_driver);
}

module_init(bcm6858_hsuart_init);
module_exit(bcm6858_hsuart_exit);

MODULE_DESCRIPTION("Broadcom BCM68580 High-Speed UART (HS_UART) driver");
MODULE_LICENSE("GPL");
