// SPDX-License-Identifier: GPL-2.0-only
/*
 * Lantern paravirtual interrupt controller.
 *
 * The co-located service shares core 0 with XNU, which owns the physical GIC.
 * Gatehouse only loans the core to the service for short synchronous stretches
 * ("lends") and runs them with HCR_EL2.IMO=1, so every physical interrupt is
 * taken to EL2.  There, gatehouse decides:
 *
 *   - an interrupt that belongs to XNU is left pending and ends the lend;
 *   - one that belongs to the service is acknowledged, its source is masked in
 *     the physical distributor, its number is recorded in a shared bitmap, and
 *     HCR_EL2.VI is raised.
 *
 * The service therefore never touches the real GIC.  This driver is the EL1
 * half of the protocol: the IRQ entry point reads the shared pending bitmap
 * and dispatches, and EOI writes the acknowledge register so gatehouse can
 * unmask the physical source again.
 *
 * Register layout (32-bit, little endian):
 *   0x000 + 4*n   pending bitmap word n
 *   0x100         acknowledge (write the interrupt number)
 *   0x104         mask        (write the interrupt number)
 *   0x108         unmask      (write the interrupt number)
 *
 * The interrupt numbers are GIC INTIDs: PPIs live at 16..31 and SPIs at 32
 * and up.  The device tree uses the usual three-cell encoding, so the
 * translation below matches the GIC binding (type 1 -> PPI, type 0 -> SPI).
 */
#include <linux/irq.h>
#include <linux/irqchip.h>
#include <linux/irqdomain.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/io.h>
#include <linux/interrupt.h>
#include <asm/exception.h>

#define LAN_NR_PEND_WORDS	32u
#define LAN_NR_IRQS		(LAN_NR_PEND_WORDS * 32u)

#define LAN_PEND(n)		(0x000u + 4u * (n))
#define LAN_ACK			0x100u
#define LAN_MASK		0x104u
#define LAN_UNMASK		0x108u

static void __iomem *lan_base;
static struct irq_domain *lan_domain;

static inline u32 lan_pending(unsigned int word)
{
	return readl_relaxed(lan_base + LAN_PEND(word));
}

static inline void lan_command(u32 reg, unsigned int intid)
{
	writel_relaxed(intid, lan_base + reg);
}

static void lan_irq_mask(struct irq_data *d)
{
	lan_command(LAN_MASK, d->hwirq);
}

static void lan_irq_unmask(struct irq_data *d)
{
	lan_command(LAN_UNMASK, d->hwirq);
}

static void lan_irq_eoi(struct irq_data *d)
{
	lan_command(LAN_ACK, d->hwirq);
}

static struct irq_chip lan_chip = {
	.name		= "lantern",
	.irq_mask	= lan_irq_mask,
	.irq_unmask	= lan_irq_unmask,
	.irq_eoi	= lan_irq_eoi,
	.flags		= IRQCHIP_SKIP_SET_WAKE,
};

static void __exception_irq_entry lan_handle_irq(struct pt_regs *regs)
{
	unsigned int word;

	for (word = 0; word < LAN_NR_PEND_WORDS; word++) {
		u32 pending = lan_pending(word);

		while (pending) {
			unsigned int intid = word * 32 + __ffs(pending);

			pending &= pending - 1;
			generic_handle_domain_irq(lan_domain, intid);
		}
	}
}

static int lan_domain_map(struct irq_domain *d, unsigned int virq,
			  irq_hw_number_t hwirq)
{
	struct irq_data *irqd = irq_get_irq_data(virq);

	/*
	 * PPIs/SGIs are per-CPU, like a GIC PPI: the arch timer requests its
	 * interrupt with request_percpu_irq(), which requires the
	 * handler-per-CPU-devid flow.
	 */
	if (hwirq < 32) {
		irq_set_percpu_devid(virq);
		irq_domain_set_info(d, virq, hwirq, &lan_chip, NULL,
				    handle_percpu_devid_irq, NULL, NULL);
	} else {
		irq_domain_set_info(d, virq, hwirq, &lan_chip, NULL,
				    handle_fasteoi_irq, NULL, NULL);
		irqd_set_single_target(irqd);
	}

	/* Avoid software retriggers messing up the ack/eoi ordering. */
	irqd_set_handle_enforce_irqctx(irqd);
	return 0;
}

static int lan_domain_xlate(struct irq_domain *d, struct device_node *node,
			    const u32 *intspec, unsigned int intsize,
			    unsigned long *out_hwirq, unsigned int *out_type)
{
	if (WARN_ON(intsize < 3))
		return -EINVAL;

	*out_hwirq = (intspec[0] ? 16 : 32) + intspec[1];
	*out_type = intspec[2] & IRQ_TYPE_SENSE_MASK;
	return 0;
}

static const struct irq_domain_ops lan_domain_ops = {
	.map	= lan_domain_map,
	.xlate	= lan_domain_xlate,
};

static int __init lan_irqchip_init(struct device_node *node,
				   struct device_node *parent)
{
	lan_base = of_iomap(node, 0);
	if (!lan_base)
		return -ENXIO;

	lan_domain = irq_domain_add_linear(node, LAN_NR_IRQS,
					   &lan_domain_ops, NULL);
	if (!lan_domain)
		return -ENOMEM;

	set_handle_irq(lan_handle_irq);
	pr_info("lantern: paravirtual irqchip\n");
	return 0;
}

IRQCHIP_DECLARE(lantern_irqchip, "lantern,irqchip", lan_irqchip_init);
