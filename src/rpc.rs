// SPDX-License-Identifier: GPL-2.0
use crate::auth::{self, TlsFiles, TokenCheck};
use crate::proto::provider_service_server::{ProviderService, ProviderServiceServer};
use crate::proto::{
    GetInfoRequest, GetInfoResponse, GetLinkStatsRequest, GetLinkStatsResponse,
    ReleaseChunksRequest, ReleaseChunksResponse, SetContributionRequest, SetContributionResponse,
    WipeRequest, WipeResponse,
};
use crate::provider::ProviderApi;
use std::io;
use std::net::SocketAddr;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::Duration;
use tonic::{Request, Response, Status};

pub struct Front {
    pub api: Option<ProviderApi>,
}

fn api(front: &Front) -> Result<&ProviderApi, Status> {
    front
        .api
        .as_ref()
        .ok_or_else(|| Status::unavailable("provider is not attached"))
}

#[tonic::async_trait]
impl ProviderService for Front {
    async fn get_info(
        &self,
        _request: Request<GetInfoRequest>,
    ) -> Result<Response<GetInfoResponse>, Status> {
        Ok(Response::new(GetInfoResponse {
            version: "info version: 1.0.0".to_string(),
        }))
    }

    async fn set_contribution(
        &self,
        request: Request<SetContributionRequest>,
    ) -> Result<Response<SetContributionResponse>, Status> {
        let total = api(self)?
            .grow(request.into_inner().num_chunks as usize)
            .map_err(|err| Status::unavailable(err.to_string()))?;
        Ok(Response::new(SetContributionResponse {
            num_chunks: total as u32,
        }))
    }

    async fn release_chunks(
        &self,
        request: Request<ReleaseChunksRequest>,
    ) -> Result<Response<ReleaseChunksResponse>, Status> {
        api(self)?
            .release(request.into_inner().gids)
            .map_err(|err| Status::unavailable(err.to_string()))?;
        Ok(Response::new(ReleaseChunksResponse {}))
    }

    async fn wipe(&self, _request: Request<WipeRequest>) -> Result<Response<WipeResponse>, Status> {
        api(self)?
            .wipe()
            .map_err(|err| Status::unavailable(err.to_string()))?;
        Ok(Response::new(WipeResponse {}))
    }

    async fn get_link_stats(
        &self,
        _request: Request<GetLinkStatsRequest>,
    ) -> Result<Response<GetLinkStatsResponse>, Status> {
        let stats = api(self)?
            .stats()
            .map_err(|err| Status::unavailable(err.to_string()))?;
        Ok(Response::new(GetLinkStatsResponse {
            connections: stats.connections,
            chunks: stats.chunks,
            transport: stats.transport,
        }))
    }
}

pub async fn serve_provider(
    addr: SocketAddr,
    stop: Arc<AtomicBool>,
    front: Front,
    tls: &TlsFiles,
    token: &str,
) -> io::Result<()> {
    auth::server(tls)?
        .add_service(ProviderServiceServer::with_interceptor(
            front,
            TokenCheck(Arc::<str>::from(token)),
        ))
        .serve_with_shutdown(addr, wait_stop(stop))
        .await
        .map_err(io::Error::other)
}

async fn wait_stop(stop: Arc<AtomicBool>) {
    while !stop.load(Ordering::Relaxed) {
        tokio::time::sleep(Duration::from_millis(50)).await;
    }
}

#[cfg(test)]
mod tests {
    use super::{serve_provider, Front};
    use crate::auth::TlsFiles;
    use crate::proto::provider_service_client::ProviderServiceClient;
    use crate::proto::provider_service_server::ProviderServiceServer;
    use crate::proto::GetInfoRequest;
    use std::sync::atomic::{AtomicBool, Ordering};
    use std::sync::Arc;
    use std::time::Duration;
    use tokio::net::TcpListener;
    use tokio_stream::wrappers::TcpListenerStream;
    use tonic::transport::Server;
    use tonic::Request;

    #[tokio::test]
    async fn get_info_uses_the_real_service_and_stops() {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let stop = Arc::new(AtomicBool::new(false));
        let stop_srv = Arc::clone(&stop);
        let server = tokio::spawn(async move {
            Server::builder()
                .add_service(ProviderServiceServer::new(Front { api: None }))
                .serve_with_incoming_shutdown(
                    TcpListenerStream::new(listener),
                    super::wait_stop(stop_srv),
                )
                .await
        });

        let mut client = ProviderServiceClient::connect(format!("http://{addr}"))
            .await
            .unwrap();
        let response = client
            .get_info(Request::new(GetInfoRequest {}))
            .await
            .unwrap()
            .into_inner();
        assert_eq!(response.version, "info version: 1.0.0");

        stop.store(true, Ordering::Relaxed);
        tokio::time::timeout(Duration::from_secs(2), server)
            .await
            .expect("server did not stop")
            .unwrap()
            .unwrap();
    }

    #[tokio::test]
    async fn serve_provider_returns_when_stop_is_set() {
        let addr = "127.0.0.1:0".parse().unwrap();
        let stop = Arc::new(AtomicBool::new(false));
        let stop_srv = Arc::clone(&stop);
        let server = tokio::spawn(async move {
            serve_provider(
                addr,
                stop_srv,
                Front { api: None },
                &TlsFiles::default(),
                "",
            )
            .await
        });
        tokio::time::sleep(Duration::from_millis(50)).await;
        stop.store(true, Ordering::Relaxed);
        tokio::time::timeout(Duration::from_secs(2), server)
            .await
            .expect("serve_provider did not return")
            .unwrap()
            .unwrap();
    }
}
