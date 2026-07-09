#obj-$(CONFIG_INFINIBAND_VIRTIO_RDMA) := virtio_rdma.o
obj-m += vrdma.o

vrdma-y := vrdma_main.o vrdma_dev.o vrdma_cmd.o vrdma_query.o vrdma_cq_pd.o vrdma_qp.o vrdma_mr.o vrdma_user.o vrdma_data.o vrdma_ib.o \
		 vrdma_netdev.o vrdma_queue.o

obj-m += vrdma_selftest.o
