// SPDX-License-Identifier: GPL-2.0
//! Shared-token admission and optional TLS for the controller and provider RPCs.
//! An empty token leaves the socket open, which is what the e2e stack uses.

use std::fs;
use std::io;
use std::net::SocketAddr;
use std::path::PathBuf;
use std::sync::Arc;

use tonic::metadata::MetadataValue;
use tonic::service::Interceptor;
use tonic::transport::{
    Certificate, Channel, ClientTlsConfig, Endpoint, Identity, Server, ServerTlsConfig,
};
use tonic::{Request, Status};

pub const TOKEN_HEADER: &str = "x-roswap-token";

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct TlsFiles {
    pub cert: Option<PathBuf>,
    pub key: Option<PathBuf>,
    pub ca: Option<PathBuf>,
    pub name: String,
}

impl TlsFiles {
    pub fn serves(&self) -> bool {
        self.cert.is_some()
    }

    pub fn dials(&self) -> bool {
        self.ca.is_some() || self.cert.is_some()
    }
}

#[derive(Clone, Debug)]
pub struct TokenCheck(pub Arc<str>);

impl Interceptor for TokenCheck {
    fn call(&mut self, request: Request<()>) -> Result<Request<()>, Status> {
        if self.0.is_empty() {
            return Ok(request);
        }
        let presented = request
            .metadata()
            .get(TOKEN_HEADER)
            .and_then(|value| value.to_str().ok());
        if presented == Some(self.0.as_ref()) {
            Ok(request)
        } else {
            Err(Status::unauthenticated("roswap token"))
        }
    }
}

#[derive(Clone, Debug)]
pub struct TokenSend(pub Arc<str>);

impl Interceptor for TokenSend {
    fn call(&mut self, mut request: Request<()>) -> Result<Request<()>, Status> {
        if self.0.is_empty() {
            return Ok(request);
        }
        let value = MetadataValue::try_from(self.0.as_ref())
            .map_err(|_| Status::internal("roswap token is not header-safe"))?;
        request.metadata_mut().insert(TOKEN_HEADER, value);
        Ok(request)
    }
}

pub fn server(tls: &TlsFiles) -> io::Result<Server> {
    let mut builder = Server::builder();
    if let (Some(cert), Some(key)) = (&tls.cert, &tls.key) {
        let identity = Identity::from_pem(fs::read(cert)?, fs::read(key)?);
        let mut cfg = ServerTlsConfig::new().identity(identity);
        if let Some(ca) = &tls.ca {
            cfg = cfg.client_ca_root(Certificate::from_pem(fs::read(ca)?));
        }
        builder = builder.tls_config(cfg).map_err(io::Error::other)?;
    } else if tls.cert.is_some() || tls.key.is_some() {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "tls_cert and tls_key are set together",
        ));
    }
    Ok(builder)
}

pub async fn connect(addr: SocketAddr, tls: &TlsFiles) -> io::Result<Channel> {
    let url = if tls.dials() {
        format!("https://{addr}")
    } else {
        format!("http://{addr}")
    };
    let mut endpoint = Endpoint::from_shared(url).map_err(io::Error::other)?;
    if tls.dials() {
        let name = if tls.name.is_empty() {
            "roswap".to_string()
        } else {
            tls.name.clone()
        };
        let mut cfg = ClientTlsConfig::new().domain_name(name);
        if let Some(ca) = tls.ca.as_ref().or(tls.cert.as_ref()) {
            cfg = cfg.ca_certificate(Certificate::from_pem(fs::read(ca)?));
        }
        if let (Some(cert), Some(key)) = (&tls.cert, &tls.key) {
            cfg = cfg.identity(Identity::from_pem(fs::read(cert)?, fs::read(key)?));
        }
        endpoint = endpoint.tls_config(cfg).map_err(io::Error::other)?;
    }
    endpoint.connect().await.map_err(io::Error::other)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::proto::provider_service_client::ProviderServiceClient;
    use crate::proto::provider_service_server::{ProviderService, ProviderServiceServer};
    use crate::proto::{GetInfoRequest, GetInfoResponse};
    use std::time::Duration;
    use tonic::{Request, Response};

    struct Info;

    #[tonic::async_trait]
    impl ProviderService for Info {
        async fn get_info(
            &self,
            _request: Request<GetInfoRequest>,
        ) -> Result<Response<GetInfoResponse>, Status> {
            Ok(Response::new(GetInfoResponse {
                version: "auth".to_string(),
            }))
        }

        async fn set_contribution(
            &self,
            _request: Request<crate::proto::SetContributionRequest>,
        ) -> Result<Response<crate::proto::SetContributionResponse>, Status> {
            Err(Status::unimplemented("test"))
        }

        async fn release_chunks(
            &self,
            _request: Request<crate::proto::ReleaseChunksRequest>,
        ) -> Result<Response<crate::proto::ReleaseChunksResponse>, Status> {
            Err(Status::unimplemented("test"))
        }

        async fn wipe(
            &self,
            _request: Request<crate::proto::WipeRequest>,
        ) -> Result<Response<crate::proto::WipeResponse>, Status> {
            Err(Status::unimplemented("test"))
        }

        async fn get_link_stats(
            &self,
            _request: Request<crate::proto::GetLinkStatsRequest>,
        ) -> Result<Response<crate::proto::GetLinkStatsResponse>, Status> {
            Err(Status::unimplemented("test"))
        }
    }

    #[tokio::test]
    async fn token_rejects_a_stranger_and_accepts_the_holder() {
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let stop = Arc::new(std::sync::atomic::AtomicBool::new(false));
        let stop_srv = Arc::clone(&stop);
        let server = tokio::spawn(async move {
            Server::builder()
                .add_service(ProviderServiceServer::with_interceptor(
                    Info,
                    TokenCheck(Arc::from("s3cret")),
                ))
                .serve_with_incoming_shutdown(
                    tokio_stream::wrappers::TcpListenerStream::new(listener),
                    async move {
                        while !stop_srv.load(std::sync::atomic::Ordering::Relaxed) {
                            tokio::time::sleep(Duration::from_millis(20)).await;
                        }
                    },
                )
                .await
        });

        let channel = connect(addr, &TlsFiles::default()).await.unwrap();
        let mut bare = ProviderServiceClient::new(channel);
        let denied = bare.get_info(Request::new(GetInfoRequest {})).await;
        assert_eq!(denied.unwrap_err().code(), tonic::Code::Unauthenticated);

        let channel = connect(addr, &TlsFiles::default()).await.unwrap();
        let mut held =
            ProviderServiceClient::with_interceptor(channel, TokenSend(Arc::from("s3cret")));
        let ok = held
            .get_info(Request::new(GetInfoRequest {}))
            .await
            .unwrap()
            .into_inner();
        assert_eq!(ok.version, "auth");

        stop.store(true, std::sync::atomic::Ordering::Relaxed);
        let _ = server.await;
    }
}
