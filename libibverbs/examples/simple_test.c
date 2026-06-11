/*
 * Minimal ibverbs API smoke test.
 *
 * Exercises common verbs on the first available RDMA device/port.
 * Works with hardware or software RoCE (rxe/siw) when the kernel RDMA
 * stack is present.
 */

#include <config.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <endian.h>

#include <infiniband/verbs.h>

static int passed;
static int failed;

static void report(const char *name, int ok)
{
	if (ok) {
		printf("[PASS] %s\n", name);
		passed++;
	} else {
		printf("[FAIL] %s: %s\n", name, strerror(errno));
		failed++;
	}
}

static int find_active_port(struct ibv_context *ctx, int *port_out)
{
	struct ibv_device_attr dev_attr;
	struct ibv_port_attr port_attr;
	uint8_t port;

	if (ibv_query_device(ctx, &dev_attr)) {
		errno = ENODEV;
		return -1;
	}

	for (port = 1; port <= dev_attr.phys_port_cnt; port++) {
		if (!ibv_query_port(ctx, port, &port_attr) &&
		    port_attr.state == IBV_PORT_ACTIVE) {
			*port_out = port;
			return 0;
		}
	}

	/* Fall back to port 1 for bring-up environments. */
	*port_out = 1;
	return 0;
}

int main(void)
{
	struct ibv_device **dev_list = NULL;
	struct ibv_context *ctx = NULL;
	struct ibv_pd *pd = NULL;
	struct ibv_mr *mr = NULL;
	struct ibv_cq *cq = NULL;
	struct ibv_comp_channel *channel = NULL;
	struct ibv_qp *qp = NULL;
	struct ibv_device_attr dev_attr;
	struct ibv_port_attr port_attr;
	union ibv_gid gid;
	uint16_t pkey;
	char buf[64];
	void *mem = NULL;
	int num_devices = 0;
	int port = 1;
	int ret = 0;

	printf("ibverbs simple API test\n");
	printf("========================\n");

	dev_list = ibv_get_device_list(&num_devices);
	report("ibv_get_device_list", dev_list != NULL);
	if (!dev_list) {
		printf("\nNo RDMA devices. On a capable host, try soft-RoCE:\n");
		printf("  sudo modprobe rdma_rxe\n");
		printf("  sudo rdma link add rxe0 type rxe netdev lo\n");
		printf("========================\n");
		printf("result: %d passed, %d failed\n", passed, failed);
		return 1;
	}

	if (num_devices == 0) {
		printf("[FAIL] device list is empty\n");
		ibv_free_device_list(dev_list);
		return 1;
	}

	printf("  device[0]: %s (guid %016llx)\n",
	       ibv_get_device_name(dev_list[0]),
	       (unsigned long long)be64toh(ibv_get_device_guid(dev_list[0])));
	report("ibv_get_device_name / ibv_get_device_guid", 1);

	ctx = ibv_open_device(dev_list[0]);
	report("ibv_open_device", ctx != NULL);
	if (!ctx)
		goto out;

	if (find_active_port(ctx, &port))
		report("find_active_port", 0);
	else
		printf("  using port %d\n", port);

	ret = ibv_query_device(ctx, &dev_attr);
	report("ibv_query_device", ret == 0);
	if (ret == 0)
		printf("  fw_ver=%s, node_guid=%016llx, ports=%u\n",
		       dev_attr.fw_ver,
		       (unsigned long long)be64toh(dev_attr.node_guid),
		       dev_attr.phys_port_cnt);

	ret = ibv_query_port(ctx, port, &port_attr);
	report("ibv_query_port", ret == 0);
	if (ret == 0)
		printf("  lid=0x%04x, state=%d, mtu=%d\n",
		       port_attr.lid, port_attr.state, port_attr.active_mtu);

	ret = ibv_query_gid(ctx, port, 0, &gid);
	report("ibv_query_gid", ret == 0);
	if (ret == 0) {
		snprintf(buf, sizeof(buf),
			 "%02x%02x:%02x%02x:%02x%02x:%02x%02x:"
			 "%02x%02x:%02x%02x:%02x%02x:%02x%02x",
			 gid.raw[0], gid.raw[1], gid.raw[2], gid.raw[3],
			 gid.raw[4], gid.raw[5], gid.raw[6], gid.raw[7],
			 gid.raw[8], gid.raw[9], gid.raw[10], gid.raw[11],
			 gid.raw[12], gid.raw[13], gid.raw[14], gid.raw[15]);
		printf("  gid[0]=%s\n", buf);
	}

	ret = ibv_query_pkey(ctx, port, 0, &pkey);
	report("ibv_query_pkey", ret == 0);
	if (ret == 0)
		printf("  pkey[0]=0x%04x\n", be16toh(pkey));

	pd = ibv_alloc_pd(ctx);
	report("ibv_alloc_pd", pd != NULL);

	mem = malloc(4096);
	if (!mem) {
		perror("malloc");
		goto out;
	}

	if (pd)
		mr = ibv_reg_mr(pd, mem, 4096, IBV_ACCESS_LOCAL_WRITE);
	report("ibv_reg_mr", mr != NULL);
	if (mr)
		printf("  lkey=0x%08x, rkey=0x%08x\n", mr->lkey, mr->rkey);

	channel = ibv_create_comp_channel(ctx);
	report("ibv_create_comp_channel", channel != NULL);

	cq = ibv_create_cq(ctx, 16, NULL, channel, 0);
	report("ibv_create_cq", cq != NULL);

	if (pd && cq) {
		struct ibv_qp_init_attr qp_attr = {
			.send_cq = cq,
			.recv_cq = cq,
			.qp_type = IBV_QPT_RC,
			.cap = {
				.max_send_wr = 1,
				.max_recv_wr = 1,
				.max_send_sge = 1,
				.max_recv_sge = 1,
			},
		};

		qp = ibv_create_qp(pd, &qp_attr);
		report("ibv_create_qp", qp != NULL);
		if (qp)
			printf("  qpn=0x%06x\n", qp->qp_num);
	}

	if (qp) {
		ret = ibv_destroy_qp(qp);
		report("ibv_destroy_qp", ret == 0);
		qp = NULL;
	}

	if (cq) {
		ret = ibv_destroy_cq(cq);
		report("ibv_destroy_cq", ret == 0);
		cq = NULL;
	}

	if (channel) {
		ret = ibv_destroy_comp_channel(channel);
		report("ibv_destroy_comp_channel", ret == 0);
		channel = NULL;
	}

	if (mr) {
		ret = ibv_dereg_mr(mr);
		report("ibv_dereg_mr", ret == 0);
		mr = NULL;
	}

	if (pd) {
		ret = ibv_dealloc_pd(pd);
		report("ibv_dealloc_pd", ret == 0);
		pd = NULL;
	}

out:
	if (ctx) {
		ret = ibv_close_device(ctx);
		report("ibv_close_device", ret == 0);
	}

	if (dev_list) {
		ibv_free_device_list(dev_list);
		report("ibv_free_device_list", 1);
	}

	free(mem);

	printf("========================\n");
	printf("result: %d passed, %d failed\n", passed, failed);

	return failed ? 1 : 0;
}
